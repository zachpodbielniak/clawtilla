/*
 * clawt-config-render.c - Rendering an agent's libreclaw configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "config/clawt-config-render.h"

#include <yaml-glib.h>

#include <glib/gstdio.h>

#include <string.h>

/*
 * libreclaw's own default, used when session.timeout_minutes reaches
 * here as something its session manager refuses (see the render below).
 */
#define CLAWT_SESSION_TIMEOUT_MINUTES_DEFAULT (30)

/*
 * libreclaw's own default for session.max_sessions
 * (lc_config_get_max_sessions()), used when the configured count is one
 * its session manager would refuse.
 */
#define CLAWT_SESSION_MAX_SESSIONS_DEFAULT (10)

/*
 * libreclaw's own defaults for session.max_wait_queue_depth,
 * session.max_queue_wait_seconds and session.max_parked, used when the
 * configured value is a negative one libreclaw would replace silently.
 */
#define CLAWT_SESSION_MAX_WAIT_QUEUE_DEPTH_DEFAULT (32)
#define CLAWT_SESSION_MAX_QUEUE_WAIT_SECONDS_DEFAULT (300)
#define CLAWT_SESSION_MAX_PARKED_DEFAULT (0)

gchar *
clawt_config_agent_state_dir(ClawtConfig *config, const gchar *agent_id)
{
    g_autofree gchar *state_dir = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    state_dir = clawt_config_get_path_value(config, "daemon.state_dir");
    if (state_dir == NULL)
        state_dir = clawt_expand_path("~/.clawtilla");

    return g_build_filename(state_dir, "agents", agent_id, NULL);
}

gchar *
clawt_config_daemon_socket_path(ClawtConfig *config)
{
    gchar *path;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);

    path = clawt_config_get_path_value(config, "daemon.socket");

    if (path == NULL)
        path = clawt_client_default_socket_path();

    return path;
}

/*
 * daemon.state_dir when the key is unset. The link socket and the
 * display directory both start here, and a display computer built
 * with no fleet config does too, so the path a desktop uses and the
 * path a mount guard refuses are one path.
 */
static gchar *
default_state_dir(void)
{
    return clawt_expand_path("~/.clawtilla");
}

gchar *
clawt_config_link_socket_path(ClawtConfig *config)
{
    g_autofree gchar *state_dir = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);

    state_dir = clawt_config_get_path_value(config, "daemon.state_dir");

    if (state_dir == NULL)
        state_dir = default_state_dir();

    return g_build_filename(state_dir, "agents.sock", NULL);
}

/*
 * Beside the operator socket rather than in the agent's state
 * directory: that directory is bound writable into the agent's box, and
 * the socket that speaks for an agent is the daemon's to place, not the
 * agent's to replace.  The default for daemon.socket is the same one the
 * daemon falls back on, so the two cannot disagree about where to look.
 */
gchar *
clawt_config_agent_socket_dir(ClawtConfig *config)
{
    g_autofree gchar *daemon_socket = NULL;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);

    daemon_socket = clawt_config_daemon_socket_path(config);
    dir = g_path_get_dirname(daemon_socket);

    return g_build_filename(dir, "agent-sockets", NULL);
}

gchar *
clawt_config_agent_socket_path(ClawtConfig *config, const gchar *agent_id)
{
    g_autofree gchar *dir = NULL;
    g_autofree gchar *name = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    dir = clawt_config_agent_socket_dir(config);
    name = g_strconcat(agent_id, ".sock", NULL);

    return g_build_filename(dir, name, NULL);
}

gchar *
clawt_config_computer_socket_dir(ClawtConfig *config, const gchar *agent_id)
{
    g_autofree gchar *daemon_socket = NULL;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    daemon_socket = clawt_config_daemon_socket_path(config);
    dir = g_path_get_dirname(daemon_socket);

    return g_build_filename(dir, "computer-sockets", agent_id, NULL);
}

gchar *
clawt_config_display_dir(ClawtConfig *config, const gchar *agent_id)
{
    g_autofree gchar *state_dir = NULL;

    g_return_val_if_fail(config == NULL || CLAWT_IS_CONFIG(config), NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    if (config != NULL)
        state_dir = clawt_config_get_path_value(config, "daemon.state_dir");
    if (state_dir == NULL)
        state_dir = default_state_dir();

    return g_build_filename(state_dir, "displays", agent_id, NULL);
}

/*
 * YAML quoting for the values we emit.
 *
 * Everything scalar goes out double-quoted rather than bare, because a
 * value like `no`, `1.0` or `@agent:example.com` changes meaning unquoted
 * and the failure shows up as a puzzling type error much later.
 */
static void
append_quoted(GString *out, const gchar *value)
{
    const gchar *p;

    g_string_append_c(out, '"');

    for (p = value; p != NULL && *p != '\0'; p++) {
        switch (*p) {
        case '"':
            g_string_append(out, "\\\"");
            break;
        case '\\':
            g_string_append(out, "\\\\");
            break;
        case '\n':
            g_string_append(out, "\\n");
            break;
        case '\r':
            /*
             * A lone CR is a YAML line break: emitted raw it is folded to
             * a space on reparse, so a CRLF-authored system prompt came
             * back subtly different from what was written.
             */
            g_string_append(out, "\\r");
            break;
        case '\t':
            g_string_append(out, "\\t");
            break;
        default:
            g_string_append_c(out, *p);
            break;
        }
    }

    g_string_append_c(out, '"');
}

static void
append_key_value(GString *out, guint indent, const gchar *key,
                 const gchar *value)
{
    guint i;

    if (value == NULL)
        return;

    for (i = 0; i < indent; i++)
        g_string_append_c(out, ' ');

    g_string_append_printf(out, "%s: ", key);
    append_quoted(out, value);
    g_string_append_c(out, '\n');
}

static void
append_key_bool(GString *out, guint indent, const gchar *key, gboolean value)
{
    guint i;

    for (i = 0; i < indent; i++)
        g_string_append_c(out, ' ');

    g_string_append_printf(out, "%s: %s\n", key, value ? "true" : "false");
}

static void
append_key_int(GString *out, guint indent, const gchar *key, gint64 value)
{
    guint i;

    for (i = 0; i < indent; i++)
        g_string_append_c(out, ' ');

    g_string_append_printf(out, "%s: %" G_GINT64_FORMAT "\n", key, value);
}

/* Whether any CLI the agent may be on is driven through tmux. */
static gboolean
runs_in_tmux(ClawtAgentConfig *agent)
{
    g_autoptr(GPtrArray) fallbacks = clawt_agent_config_get_fallbacks(agent);
    guint i;

    if (g_strcmp0(lc_provider_type_normalize(
                      clawt_agent_config_get_string(agent, "model.provider"),
                      "agent"), "claude-tmux") == 0)
        return TRUE;

    for (i = 0; i < fallbacks->len; i++) {
        const ClawtModelFallback *entry = g_ptr_array_index(fallbacks, i);

        if (g_strcmp0(lc_provider_type_normalize(entry->provider, "agent"),
                      "claude-tmux") == 0)
            return TRUE;
    }

    return FALSE;
}

/* Whether @name is one of git's variables and nothing but a name. */
static gboolean
is_git_variable(const gchar *name)
{
    const gchar *p;

    if (!g_str_has_prefix(name, "GIT_"))
        return FALSE;

    for (p = name; *p != '\0'; p++) {
        if (!g_ascii_isalnum(*p) && *p != '_')
            return FALSE;
    }

    return TRUE;
}

/*
 * ai.environment, which libreclaw starts every CLI of the agent with: for
 * the CLIs that do not have their environment from the agent's process.
 *
 * An embedded agent's CLI has the daemon's, so all of the agent's env: is
 * here: it reached nothing.  With confined tools, what their git is told
 * (clawt_agent_launch_git_environment()).  And a CLI in tmux is a child
 * of a server all agents share: ai-glib keeps every GIT_* of that away
 * from it, so the ones the operator gave this agent are named here too.
 * They may hold a credential, and the file is 0600.
 */
static void
append_cli_environment(GString *out, ClawtAgentConfig *agent,
                       const gchar *state_dir)
{
    g_autoptr(GHashTable) variables =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_autoptr(GList) names = NULL;
    gboolean embedded = (ClawtRuntimeType)clawt_agent_config_get_enum(
        agent, "runtime.type") == CLAWT_RUNTIME_EMBEDDED;
    GList *at;

    if (embedded || runs_in_tmux(agent)) {
        g_autoptr(GHashTable) env = clawt_agent_config_get_env(agent);
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        g_hash_table_iter_init(&iter, env);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            if (value != NULL && (embedded || is_git_variable(key)))
                g_hash_table_replace(variables, g_strdup(key),
                                     g_strdup(value));
        }
    }

    /* Last, so that nothing the agent's env: says undoes it. */
    if (clawt_agent_confine_tools_wanted(agent) && state_dir != NULL) {
        g_autofree gchar *git_dir = clawt_agent_launch_git_dir(state_dir);

        clawt_agent_launch_git_environment(variables, git_dir);
    }

    if (g_hash_table_size(variables) == 0)
        return;

    names = g_list_sort(g_hash_table_get_keys(variables),
                        (GCompareFunc)g_strcmp0);

    g_string_append(out, "  environment:\n");
    for (at = names; at != NULL; at = at->next)
        append_key_value(out, 4, at->data,
                         g_hash_table_lookup(variables, at->data));
}

static void
append_string_list(GString *out, guint indent, const gchar *key, GStrv list)
{
    guint i;
    gsize j;

    if (list == NULL || list[0] == NULL)
        return;

    for (i = 0; i < indent; i++)
        g_string_append_c(out, ' ');

    g_string_append_printf(out, "%s:\n", key);

    for (j = 0; list[j] != NULL; j++) {
        for (i = 0; i < indent + 2; i++)
            g_string_append_c(out, ' ');

        g_string_append(out, "- ");
        append_quoted(out, list[j]);
        g_string_append_c(out, '\n');
    }
}

/*
 * Re-indents a serialised subtree so it can be dropped in under a key.
 *
 * The generator emits at column zero; nesting it under `session:` or a
 * channel needs every line pushed right by the same amount, blank lines
 * left alone so they do not become trailing whitespace.
 */
static void
append_block(GString *out, guint indent, const gchar *yaml)
{
    g_auto(GStrv) lines = NULL;
    gsize i;

    if (yaml == NULL)
        return;

    lines = g_strsplit(yaml, "\n", -1);

    for (i = 0; lines[i] != NULL; i++) {
        guint j;

        /* Document markers would end the document we are nesting into. */
        if (g_str_has_prefix(lines[i], "---") ||
            g_str_has_prefix(lines[i], "..."))
            continue;

        if (lines[i][0] == '\0') {
            /* A blank line stays blank rather than becoming indentation. */
            if (lines[i + 1] != NULL)
                g_string_append_c(out, '\n');
            continue;
        }

        for (j = 0; j < indent; j++)
            g_string_append_c(out, ' ');

        g_string_append(out, lines[i]);
        g_string_append_c(out, '\n');
    }
}

/*
 * Plans one secret into its own file, 0600 (VENTURE #358: resolved by
 * the render worker, since a reference may run a command).
 *
 * The value never goes into the rendered YAML: that file is meant to be
 * readable, copied into bug reports and diffed, and a token in it would
 * leak by the most ordinary possible route.
 */
static gboolean
plan_secret_file(ClawtConfig             *config,
                 ClawtIntegrationBinding *binding,
                 const gchar             *key,
                 const gchar             *base_dir,
                 const gchar             *dir,
                 const gchar             *filename,
                 const gchar             *json_member,
                 ClawtFilePlan           *plan,
                 GError                 **error)
{
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *what = NULL;

    if (binding == NULL)
        return TRUE;

    ref = clawt_integration_binding_get_secret(binding, key);

    if (ref == NULL) {
        g_autofree gchar *where = NULL;

        if (!clawt_integration_binding_key_is_credential(binding, key))
            return TRUE;

        where = clawt_integration_binding_describe_key(binding, key);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "%s needs a secret reference such as {env: NAME}, "
                    "{file: PATH} or {command: \"...\"}; without one the "
                    "agent's config would name a credential file that is "
                    "never written, and it would start and never "
                    "authenticate", where);
        return FALSE;
    }

    path = g_build_filename(dir, filename, NULL);

    /*
     * Named by reference, never by value, and reported as a failure of
     * that one credential -- an agent whose Matrix token cannot be
     * fetched should say so rather than start silently deaf.
     */
    what = g_strdup_printf("%s (%s)", key,
                           clawt_integration_binding_get_name(binding));

    clawt_file_plan_secret(plan, path, ref, base_dir,
                           (guint)clawt_config_get_int(config,
                               "secrets.command_timeout_seconds"),
                           what, json_member, NULL);

    return TRUE;
}

/*
 * Plans a two-value credential file, as the email channel expects.
 */
static void
plan_login_file(ClawtConfig             *config,
                ClawtIntegrationBinding *binding,
                const gchar             *username,
                const gchar             *password_key,
                const gchar             *base_dir,
                const gchar             *dir,
                const gchar             *filename,
                ClawtFilePlan           *plan)
{
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *what = NULL;

    if (binding == NULL)
        return;

    ref = clawt_integration_binding_get_secret(binding, password_key);
    if (ref == NULL || username == NULL)
        return;

    path = g_build_filename(dir, filename, NULL);
    what = g_strdup_printf("%s (%s)", password_key,
                           clawt_integration_binding_get_name(binding));

    clawt_file_plan_secret(plan, path, ref, base_dir,
                           (guint)clawt_config_get_int(config,
                               "secrets.command_timeout_seconds"),
                           what, NULL, username);
}

/* The files the channel blocks name, whichever of them an agent has. */
static const gchar *const channel_files[] = {
    "matrix_credentials.json", "imap_credentials.json",
    "smtp_credentials.json"
};

/*
 * Plans the removal of the credential files @agent has no use for now.
 *
 * A file in there was only ever written: an integration removed, or
 * scoped to somebody else, left its token and its password where the
 * agent reads them (VENTURE #1034).  The channels' three are clawtilla's
 * by name; any other goes if an earlier render put it there.
 */
static void
plan_prune_credentials(ClawtConfig          *config,
                       ClawtAgentConfig     *agent,
                       GHashTable           *credentials,
                       ClawtEgressBrokerPlan *broker,
                       const gchar          *dir,
                       ClawtFilePlan        *plan)
{
    g_autoptr(GPtrArray) keep = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) bindings =
        clawt_integration_resolve_for_agent(config, agent);
    ClawtIntegrationBinding *matrix =
        clawt_integration_find_binding(bindings, "matrix");
    ClawtIntegrationBinding *email =
        clawt_integration_find_binding(bindings, "email");
    g_autoptr(ClawtSecretRef) token = (matrix != NULL)
        ? clawt_integration_binding_get_secret(matrix, "access_token") : NULL;
    g_autoptr(ClawtSecretRef) password = (email != NULL)
        ? clawt_integration_binding_get_secret(email, "password") : NULL;
    GHashTableIter iter;
    gpointer key;
    guint i;

    g_hash_table_iter_init(&iter, credentials);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        g_autofree gchar *upper = g_ascii_strup(key, -1);

        if (!clawt_egress_broker_plan_is_brokered(broker, upper))
            g_ptr_array_add(keep, g_strdup(key));
    }

    /* As plan_secret_file() and plan_login_file() decide it. */
    for (i = 0; i < G_N_ELEMENTS(channel_files); i++) {
        gboolean wanted = (i == 0)
            ? token != NULL
            : password != NULL &&
              clawt_integration_binding_get_string(email, "username") != NULL;

        if (wanted) {
            g_ptr_array_add(keep, g_strdup(channel_files[i]));
        } else if (!g_hash_table_contains(credentials, channel_files[i])) {
            g_autofree gchar *path = g_build_filename(dir, channel_files[i],
                                                      NULL);

            clawt_file_plan_remove(plan, path);
        }
    }

    g_ptr_array_sort_values(keep, (GCompareFunc)g_strcmp0);
    g_ptr_array_add(keep, NULL);
    clawt_file_plan_prune(plan, dir, (const gchar * const *)keep->pdata);
}

/* ── Channel blocks ──────────────────────────────────────────────── */

static void
render_clawtilla_channel(GString          *out,
                         ClawtAgentConfig *agent,
                         const gchar      *link_socket,
                         const gchar      *state_dir,
                         gboolean          has_matrix)
{
    g_autofree gchar *token_file = g_build_filename(state_dir, "token", NULL);

    g_string_append(out, "  clawtilla:\n");
    append_key_bool(out, 4, "enabled", TRUE);
    append_key_value(out, 4, "socket", link_socket);
    append_key_value(out, 4, "agent_id", clawt_agent_config_get_id(agent));
    append_key_value(out, 4, "token_file", token_file);

    /*
     * Reconnection is on by default and matters more here than for most
     * channels: the daemon restarts whenever the fleet config changes, and
     * an agent that gave up on the first drop would sit idle until
     * somebody noticed it had.
     */
    append_key_int(out, 4, "reconnect_backoff_seconds", 5);

    /*
     * No "Still working..." notes.  libreclaw posts one every five
     * minutes by default on every channel that is not email, into the
     * room *and the thread* of the message being worked on -- and a
     * thread here is a clawtilla task id, so each note arrived looking
     * exactly like the agent's answer.  A routine therefore reported
     * `completed` with the text "Still working..." as its result while
     * the work had not started.  The daemon guards against that now, but
     * a message nothing can tell from an answer is better not generated.
     *
     * Nothing is lost by it: the same turn already raises the typing
     * indicator, which both clients show as a live activity line for as
     * long as it runs.  The note was a second, worse answer to the same
     * question, and it landed in the operator's transcript.
     */
    append_key_bool(out, 4, "progress_enabled", FALSE);

    /*
     * What replaced them.  libreclaw reports the tools the agent
     * reaches for and the prose it writes between them as *steps*,
     * which travel as telemetry rather than as posts: they are never
     * delivered, never queued and never written to the transcript, so
     * an agent watching a peer work does not take a turn over one.
     *
     * Written even at the default for the same reason the watchdog is:
     * a config that states the value is a config somebody can read the
     * answer out of, and `false` has to be rendered or leaving the key
     * out would restore the channel's own default instead of honouring
     * the fleet's.
     */
    append_key_bool(out, 4, "steps_enabled",
                    clawt_agent_config_get_boolean(agent,
                                                   "runtime.stream_steps"));

    /*
     * Which of the agent's other channels the daemon may start a turn
     * on (libreclaw 0.30.4).  Matrix, for an agent that has it: the
     * answer to something it asked a teammate while answering in a
     * Matrix room goes back into that conversation.  Without the line
     * libreclaw refuses every such message.
     */
    if (has_matrix) {
        gchar *channels[] = { (gchar *)"matrix", NULL };

        append_string_list(out, 4, "inject_channels", channels);
    }
}

/*
 * Every channel below reads through a binding rather than out of the
 * agent's own block, so a Matrix account configured once at the top level
 * and pointed at four agents renders exactly what four inline blocks
 * would have.  There is one code path, so there is one behaviour.
 */
/*
 * The fleet's other Matrix accounts, for libreclaw's `bot_users`.
 *
 * Two agents in one Matrix room answer each other for as long as both
 * are willing, and clawtilla sees none of it: the turns run inside each
 * agent's libreclaw, on its Matrix channel.  libreclaw stops answering a
 * bot after a few of its messages in a row (`max_bot_replies`), but it
 * cannot tell a bot from a person by a Matrix id -- it has to be told
 * which accounts are bots, and the fleet's own are the ones clawtilla
 * knows.  Every other agent's `user_id`, once each, never this agent's
 * own (two agents may share an account).
 *
 * Returns: (transfer full): the ids, possibly none
 */
static GStrv
fleet_matrix_users(ClawtConfig *config, const gchar *own)
{
    g_autoptr(GPtrArray) users = g_ptr_array_new_with_free_func(g_free);
    GPtrArray *agents = clawt_config_get_agents(config);
    guint i;

    for (i = 0; agents != NULL && i < agents->len; i++) {
        g_autoptr(GPtrArray) bindings =
            clawt_integration_resolve_for_agent(config,
                                                g_ptr_array_index(agents, i));
        ClawtIntegrationBinding *matrix =
            clawt_integration_find_binding(bindings, "matrix");
        const gchar *user = (matrix != NULL)
            ? clawt_integration_binding_get_string(matrix, "user_id") : NULL;

        if (user == NULL || *user == '\0' || g_strcmp0(user, own) == 0 ||
            g_ptr_array_find_with_equal_func(users, user, g_str_equal, NULL))
            continue;

        g_ptr_array_add(users, g_strdup(user));
    }

    g_ptr_array_add(users, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&users), FALSE);
}

gboolean
clawt_config_is_fleet_matrix_user(ClawtConfig *config, const gchar *user_id)
{
    g_auto(GStrv) users = NULL;

    g_return_val_if_fail(config != NULL, FALSE);

    if (user_id == NULL)
        return FALSE;

    users = fleet_matrix_users(config, NULL);
    return g_strv_contains((const gchar *const *)users, user_id);
}

/*
 * The matrix-glib channel's keys (VENTURE #475).
 *
 * `encryption`, `backend` and `device_id` are written only when the
 * integration writes them: unset is libreclaw's own default, and leaving
 * the key out leaves the agent's `libreclaw:` passthrough free to set it
 * instead (a key clawtilla rendered is one the passthrough may not
 * repeat).  Reading an unset key would also read the schema's default --
 * `backend`'s is notify's "desktop".
 *
 * The two trust keys are written whenever the channel is matrix-glib,
 * at clawtilla's defaults when unset: share with verified devices only
 * (since 0.96.0, VENTURE #806; `all` before, decision e21e4fd3, from when
 * libreclaw could not verify devices) and accept unverified -- answered,
 * never privileged.  So an agent gets the same policy whichever libreclaw
 * it runs -- which is also why clawtilla's default had to move with
 * libreclaw 0.45.0's: rendered as `all`, it kept the strict default from
 * every clawtilla agent.
 */
static void
render_matrix_encryption(GString *out, ClawtIntegrationBinding *binding)
{
    static const gchar *const strings[] = {
        "backend", "device_id", NULL
    };
    static const struct {
        const gchar *key;
        const gchar *fallback;
    } trust[] = {
        { "encryption_share",  CLAWT_MATRIX_ENCRYPTION_SHARE_DEFAULT },
        { "encryption_accept", CLAWT_MATRIX_ENCRYPTION_ACCEPT_DEFAULT }
    };
    guint i;

    if (clawt_integration_binding_has_key(binding, "encryption"))
        append_key_bool(out, 4, "encryption",
                        clawt_integration_binding_get_boolean(binding,
                                                              "encryption"));

    if (clawt_integration_matrix_wants_glib(binding)) {
        for (i = 0; i < G_N_ELEMENTS(trust); i++) {
            const gchar *value = NULL;

            if (clawt_integration_binding_has_key(binding, trust[i].key))
                value = clawt_integration_binding_get_string(binding,
                                                             trust[i].key);

            append_key_value(out, 4, trust[i].key,
                             (value != NULL && *value != '\0')
                                 ? value : trust[i].fallback);
        }
    } else {
        /* Plain channel: only what was written, for libreclaw to judge. */
        for (i = 0; i < G_N_ELEMENTS(trust); i++) {
            const gchar *value;

            if (!clawt_integration_binding_has_key(binding, trust[i].key))
                continue;

            value = clawt_integration_binding_get_string(binding,
                                                         trust[i].key);

            if (value != NULL && *value != '\0')
                append_key_value(out, 4, trust[i].key, value);
        }
    }

    for (i = 0; strings[i] != NULL; i++) {
        const gchar *value;

        if (!clawt_integration_binding_has_key(binding, strings[i]))
            continue;

        value = clawt_integration_binding_get_string(binding, strings[i]);

        if (value != NULL && *value != '\0')
            append_key_value(out, 4, strings[i], value);
    }
}

/*
 * Keys passed to libreclaw exactly as the integration writes them, and
 * not at all when it does not: unset is libreclaw's own default, and a
 * key left out leaves the agent's `libreclaw:` passthrough free to set
 * it.  Each is rendered by the type its `integrations.*` schema entry
 * declares, so a list here is only which keys, never how they read.
 */
static const gchar *const matrix_written_keys[] = {
    /* libreclaw 0.44.0, matrix-glib (VENTURE #723) */
    "thread_sessions",
    NULL
};

static const gchar *const email_written_keys[] = {
    /* libreclaw 0.44.0 (VENTURE #714) */
    "require_dmarc", "trusted_authserv_id",
    NULL
};

static void
render_written_keys(GString                 *out,
                    ClawtIntegrationBinding *binding,
                    const gchar *const      *keys)
{
    guint i;

    for (i = 0; keys[i] != NULL; i++) {
        g_autofree gchar *schema_key = NULL;
        const ClawtSchemaEntry *entry;
        const gchar *value;

        if (!clawt_integration_binding_has_key(binding, keys[i]))
            continue;

        schema_key = g_strdup_printf("integrations.%s", keys[i]);
        entry = clawt_config_schema_lookup(schema_key);

        if (entry == NULL) {
            g_warning("integration key %s has no schema entry; not "
                      "rendered", keys[i]);
            continue;
        }

        if (entry->type == CLAWT_SCHEMA_BOOLEAN) {
            append_key_bool(out, 4, keys[i],
                            clawt_integration_binding_get_boolean(binding,
                                                                  keys[i]));
        } else if (entry->type == CLAWT_SCHEMA_INT) {
            append_key_int(out, 4, keys[i],
                           clawt_integration_binding_get_int(binding,
                                                             keys[i]));
        } else if (entry->type == CLAWT_SCHEMA_STRING) {
            value = clawt_integration_binding_get_string(binding, keys[i]);
            if (value != NULL && *value != '\0')
                append_key_value(out, 4, keys[i], value);
        } else {
            /* A list or a secret needs its own rendering, not this. */
            g_warning("integration key %s is not a scalar; not rendered",
                      keys[i]);
        }
    }
}

static void
render_matrix_channel(GString                 *out,
                      ClawtConfig             *config,
                      ClawtIntegrationBinding *binding,
                      const gchar             *token_path)
{
    g_auto(GStrv) rooms = NULL;
    g_auto(GStrv) bots = NULL;

    if (binding == NULL)
        return;

    g_string_append(out, "  matrix:\n");
    append_key_bool(out, 4, "enabled", TRUE);
    append_key_value(out, 4, "homeserver",
                     clawt_integration_binding_get_string(binding,
                                                          "homeserver"));
    append_key_value(out, 4, "user_id",
                     clawt_integration_binding_get_string(binding, "user_id"));
    append_key_value(out, 4, "access_token_file", token_path);

    rooms = clawt_integration_binding_get_string_list(binding, "rooms");
    append_string_list(out, 4, "rooms", rooms);

    append_key_bool(out, 4, "require_mention",
                    clawt_integration_binding_get_boolean(binding,
                                                          "require_mention"));

    render_matrix_encryption(out, binding);
    render_written_keys(out, binding, matrix_written_keys);

    /* The rest of the fleet, so two agents cannot answer each other for ever. */
    bots = fleet_matrix_users(config,
        clawt_integration_binding_get_string(binding, "user_id"));
    append_string_list(out, 4, "bot_users", bots);
}

/*
 * Whether an agent's `libreclaw:` passthrough asks for the matrix-glib
 * channel itself: `channels.matrix.encryption: true` or
 * `channels.matrix.backend: matrix-glib`.  The passthrough's channel keys
 * are merged into the rendered block, so this is as much the agent's
 * Matrix channel as the integration's keys are.  Parses a string; no I/O.
 */
static gboolean
passthrough_matrix_wants_glib(const gchar *passthrough)
{
    g_autoptr(YamlParser) parser = NULL;
    g_autoptr(YamlDocument) document = NULL;
    YamlNode *node;
    YamlMapping *matrix;
    YamlNode *value;

    if (passthrough == NULL || *passthrough == '\0')
        return FALSE;

    parser = yaml_parser_new();

    if (!yaml_parser_load_from_data(parser, passthrough, -1, NULL))
        return FALSE;

    document = yaml_parser_dup_document(parser, 0);
    node = (document != NULL) ? yaml_document_get_root(document) : NULL;

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return FALSE;

    node = yaml_mapping_get_member(yaml_node_get_mapping(node), "channels");

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return FALSE;

    node = yaml_mapping_get_member(yaml_node_get_mapping(node), "matrix");

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return FALSE;

    matrix = yaml_node_get_mapping(node);

    value = yaml_mapping_get_member(matrix, "encryption");

    if (value != NULL && yaml_node_get_node_type(value) == YAML_NODE_SCALAR &&
        yaml_node_get_boolean(value))
        return TRUE;

    value = yaml_mapping_get_member(matrix, "backend");

    return value != NULL &&
           yaml_node_get_node_type(value) == YAML_NODE_SCALAR &&
           g_strcmp0(yaml_node_get_string(value), "matrix-glib") == 0;
}

gboolean
clawt_config_agent_wants_matrix_glib(ClawtConfig      *config,
                                     ClawtAgentConfig *agent)
{
    g_autoptr(GPtrArray) bindings = NULL;
    g_autofree gchar *passthrough = NULL;
    ClawtIntegrationBinding *matrix;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), FALSE);
    g_return_val_if_fail(agent != NULL, FALSE);

    bindings = clawt_integration_resolve_for_agent(config, agent);
    matrix = clawt_integration_find_binding(bindings, "matrix");

    if (matrix != NULL && clawt_integration_matrix_wants_glib(matrix))
        return TRUE;

    passthrough = clawt_agent_config_get_raw_yaml(agent, "libreclaw");

    return passthrough_matrix_wants_glib(passthrough);
}

/*
 * The refusal for an embedded agent with the matrix-glib channel.
 *
 * Decision 0b6f1393: SQLCipher and plain SQLite export the same symbols
 * and one of them serves a whole process, and clawtillad needs plain
 * SQLite (FTS5), so the matrix-glib channel and its SQLCipher store live
 * only in the libreclaw executable.  An embedded agent runs on the liblc
 * inside clawtillad, where libreclaw would refuse the channel and start
 * the agent without Matrix -- an agent that looks configured and never
 * hears its rooms.  Refusing the render instead stops the start, and
 * every surface that shows a render error shows the fix.
 */
static gboolean
check_matrix_runtime(ClawtConfig       *config,
                     ClawtAgentConfig  *agent,
                     GError           **error)
{
    if ((ClawtRuntimeType)clawt_agent_config_get_enum(agent,
                                                      "runtime.type") !=
            CLAWT_RUNTIME_EMBEDDED)
        return TRUE;

    if (!clawt_config_agent_wants_matrix_glib(config, agent))
        return TRUE;

    g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "its Matrix channel asks for encrypted rooms "
                        "(encryption: true or backend: matrix-glib), which "
                        "only the libreclaw executable has: clawtillad never "
                        "links matrix-glib or SQLCipher, so an embedded "
                        "agent cannot run it. Set runtime.type: process, on "
                        "a libreclaw built with MATRIX_GLIB=1 (the default "
                        "`make`), or set the integration's backend: "
                        "libsoup");
    return FALSE;
}

static void
render_email_channel(GString                 *out,
                     ClawtIntegrationBinding *binding,
                     const gchar             *imap_path,
                     const gchar             *smtp_path)
{
    g_auto(GStrv) folders = NULL;

    if (binding == NULL)
        return;

    g_string_append(out, "  email:\n");
    append_key_bool(out, 4, "enabled", TRUE);
    append_key_value(out, 4, "imap_host",
                     clawt_integration_binding_get_string(binding,
                                                          "imap_host"));
    append_key_int(out, 4, "imap_port",
                   clawt_integration_binding_get_int(binding, "imap_port"));
    append_key_value(out, 4, "imap_credentials_file", imap_path);

    folders = clawt_integration_binding_get_string_list(binding, "folders");
    append_string_list(out, 4, "folders", folders);

    append_key_value(out, 4, "smtp_host",
                     clawt_integration_binding_get_string(binding,
                                                          "smtp_host"));
    append_key_int(out, 4, "smtp_port",
                   clawt_integration_binding_get_int(binding, "smtp_port"));
    append_key_value(out, 4, "smtp_credentials_file", smtp_path);

    render_written_keys(out, binding, email_written_keys);
}

/*
 * The channels a `libreclaw:` passthrough declares, keyed by channel id.
 *
 * clawtilla refuses a passthrough that redeclares a section it renders
 * itself -- YAML keeps the last of two identical top-level keys, so
 * clawtilla's own block would be silently discarded.  That refusal is
 * right and it made `channels:` unreachable: libreclaw's webhook routing
 * lives at `channels.webhook.endpoints`, which is a list of objects with
 * nested targets and has no sensible spelling in a flat schema.  So the
 * listener could be configured, scoped and health-checked, and could
 * never receive anything.
 *
 * The collision hazard is **per key**, not per section, so that is where
 * the check belongs.  Each channel's own keys are merged into the block
 * clawtilla rendered, and a key clawtilla already wrote is refused by
 * name rather than the whole edit.
 *
 * Each value is the channel's keys already rendered at four spaces,
 * which is the indent they land at -- produced by yaml-glib rather than
 * by re-emitting the nodes here, so a nested sequence of mappings comes
 * out as YAML rather than as an approximation of it.
 *
 * Returns: (transfer full) (nullable): id -> rendered keys, or %NULL
 */
static GHashTable *
passthrough_channels(const gchar *passthrough, GHashTable **out_keys,
                     GError **error)
{
    g_autoptr(YamlParser) parser = NULL;
    g_autoptr(YamlDocument) document = NULL;
    YamlNode *root;
    YamlNode *channels;
    YamlMapping *mapping;
    g_autoptr(GList) ids = NULL;
    GList *walk;
    GHashTable *blocks;

    *out_keys = NULL;

    if (passthrough == NULL || *passthrough == '\0')
        return NULL;

    parser = yaml_parser_new();

    if (!yaml_parser_load_from_data(parser, passthrough, -1, error))
        return NULL;

    document = yaml_parser_dup_document(parser, 0);

    if (document == NULL)
        return NULL;

    root = yaml_document_get_root(document);

    if (root == NULL ||
        yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
        return NULL;

    channels = yaml_mapping_get_member(yaml_node_get_mapping(root), "channels");

    if (channels == NULL ||
        yaml_node_get_node_type(channels) != YAML_NODE_MAPPING)
        return NULL;

    mapping = yaml_node_get_mapping(channels);
    ids = yaml_mapping_get_members(mapping);

    blocks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    *out_keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                      (GDestroyNotify)g_strfreev);

    for (walk = ids; walk != NULL; walk = walk->next) {
        const gchar *id = walk->data;
        YamlNode *channel = yaml_mapping_get_member(mapping, id);
        g_autoptr(YamlMapping) wrapper_inner = NULL;
        g_autoptr(YamlMapping) wrapper_outer = NULL;
        g_autoptr(YamlNode) inner_node = NULL;
        g_autoptr(YamlNode) outer_node = NULL;
        g_autoptr(YamlGenerator) generator = NULL;
        g_autofree gchar *text = NULL;
        g_auto(GStrv) lines = NULL;
        g_autoptr(GString) body = NULL;
        gsize i;

        if (channel == NULL ||
            yaml_node_get_node_type(channel) != YAML_NODE_MAPPING)
            continue;

        /*
         * Generated inside `channels: <id>:` and then the two heading
         * lines are dropped, so the indentation is yaml-glib's own
         * rather than something counted by hand here.
         */
        wrapper_inner = yaml_mapping_new();
        yaml_mapping_set_member(wrapper_inner, id, channel);
        inner_node = yaml_node_new_mapping(wrapper_inner);

        wrapper_outer = yaml_mapping_new();
        yaml_mapping_set_member(wrapper_outer, "channels", inner_node);
        outer_node = yaml_node_new_mapping(wrapper_outer);

        generator = yaml_generator_new();
        yaml_generator_set_root(generator, outer_node);
        text = yaml_generator_to_data(generator, NULL, NULL);

        if (text == NULL)
            continue;

        lines = g_strsplit(text, "\n", -1);
        body = g_string_new(NULL);

        for (i = 0; lines[i] != NULL; i++) {
            /* "channels:" and "  <id>:" are ours, not the channel's. */
            if (i < 2 || *lines[i] == '\0')
                continue;

            g_string_append(body, lines[i]);
            g_string_append_c(body, '\n');
        }

        g_hash_table_insert(blocks, g_strdup(id),
                            g_strdup(body->str));

        {
            g_autoptr(GList) keys = yaml_mapping_get_members(
                yaml_node_get_mapping(channel));
            g_autoptr(GPtrArray) names = g_ptr_array_new();
            GList *key;

            for (key = keys; key != NULL; key = key->next)
                g_ptr_array_add(names, g_strdup(key->data));

            g_ptr_array_add(names, NULL);
            g_hash_table_insert(*out_keys, g_strdup(id),
                                g_strdupv((GStrv)names->pdata));

            for (i = 0; i + 1 < names->len; i++)
                g_free(g_ptr_array_index(names, i));
        }
    }

    return blocks;
}

/*
 * The passthrough with its `channels:` taken out.
 *
 * Its channels went into clawtilla's own block, and left here as well
 * they would be a second top-level `channels:` -- YAML keeps the last,
 * which is the exact collision the whole-section refusal existed to
 * prevent.  Line-based rather than a reparse-and-regenerate: everything
 * else in the passthrough is copied across verbatim on purpose, and
 * round-tripping it through a parser would quietly reformat somebody's
 * file.
 */
static gchar *
passthrough_without_channels(const gchar *passthrough)
{
    g_auto(GStrv) lines = g_strsplit(passthrough, "\n", -1);
    g_autoptr(GString) out = g_string_new(NULL);
    gboolean skipping = FALSE;
    gsize i;

    for (i = 0; lines[i] != NULL; i++) {
        if (g_str_has_prefix(lines[i], "channels:")) {
            skipping = TRUE;
            continue;
        }

        /* Anything back at the left margin ends the section. */
        if (skipping) {
            if (lines[i][0] == '\0' || g_ascii_isspace(lines[i][0]))
                continue;

            skipping = FALSE;
        }

        g_string_append(out, lines[i]);
        g_string_append_c(out, '\n');
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * Splices those channels into the block clawtilla rendered.
 *
 * A key clawtilla already wrote for that channel is refused by name --
 * that is the collision the whole-section refusal was protecting against,
 * checked where it actually is.  The check reads the text that was
 * *emitted* rather than a list of what the renderers write, because a
 * hand-maintained list of an option's keys is exactly what drifts.
 */
static gboolean
merge_passthrough_channels(GString *channels, GHashTable *blocks,
                           GHashTable *keys, GError **error)
{
    GHashTableIter iter;
    gpointer id;
    gpointer text;

    if (blocks == NULL)
        return TRUE;

    g_hash_table_iter_init(&iter, blocks);

    while (g_hash_table_iter_next(&iter, &id, &text)) {
        g_autofree gchar *heading = g_strdup_printf("\n  %s:\n",
                                                    (const gchar *)id);
        const gchar *start = strstr(channels->str, heading);
        GStrv names = g_hash_table_lookup(keys, id);
        gsize insert_at;
        gsize i;

        if (start == NULL) {
            /* A channel clawtilla does not render at all: emitted whole. */
            g_string_append_printf(channels, "  %s:\n%s", (const gchar *)id,
                                   (const gchar *)text);
            continue;
        }

        /*
         * The block runs to the next line at two-space indent, or to the
         * end of the section.
         */
        {
            const gchar *scan = start + strlen(heading);
            const gchar *end = scan;

            while (*end != '\0') {
                const gchar *line_end = strchr(end, '\n');

                if (end[0] != ' ' || end[1] != ' ')
                    break;

                if (end[2] != ' ' && end[2] != '\0' && end[2] != '\n')
                    break;

                if (line_end == NULL) {
                    end += strlen(end);
                    break;
                }

                end = line_end + 1;
            }

            for (i = 0; names != NULL && names[i] != NULL; i++) {
                g_autofree gchar *needle = g_strdup_printf("    %s:",
                                                            names[i]);
                const gchar *found = strstr(scan, needle);

                if (found != NULL && found < end) {
                    g_set_error(error, CLAWT_ERROR,
                                CLAWT_ERROR_CONFIG_INVALID,
                                "the libreclaw: block sets "
                                "channels.%s.%s, which clawtilla renders "
                                "itself; set it through the integration "
                                "instead", (const gchar *)id, names[i]);
                    return FALSE;
                }
            }

            insert_at = (gsize)(end - channels->str);
        }

        g_string_insert(channels, (gssize)insert_at, (const gchar *)text);
    }

    return TRUE;
}

static void
render_webhook_channel(GString *out, ClawtIntegrationBinding *binding)
{
    if (binding == NULL)
        return;

    g_string_append(out, "  webhook:\n");
    append_key_bool(out, 4, "enabled", TRUE);
    append_key_int(out, 4, "listen_port",
                   clawt_integration_binding_get_int(binding, "port"));

    /*
     * libreclaw 0.45.0 caps a body before it reads it or checks its token
     * (its VENTURE #800); rendered always, so the cap the schema
     * documents is the one the agent has.
     */
    append_key_int(out, 4, "max_body_bytes",
                   clawt_integration_binding_get_int(binding,
                                                     "max_body_bytes"));

    /*
     * The loopback unless somebody widened it.  libreclaw's own default
     * is every interface, which is the behaviour it has always had --
     * clawtilla names an address so an agent's endpoint, which can run a
     * shell command, is not reachable from wherever the machine happens
     * to be reachable from because nobody said otherwise.
     */
    {
        const gchar *address =
            clawt_integration_binding_get_string(binding, "bind_address");

        append_key_value(out, 4, "bind_address",
                         (address != NULL && *address != '\0')
                             ? address : "127.0.0.1");
    }
}


/*
 * The standing rule an agent with a computer needs on every turn.
 *
 * An agent runs as a libreclaw process on the *host*.  Its own bash,
 * read and write tools therefore touch the host filesystem, and its
 * container is reachable only through clawtilla_computer_exec.  Nothing
 * told it that, so an agent with a perfectly good container sat in its
 * workspace running commands on the machine clawtilla runs on and
 * reporting, correctly, that it did not appear to be in a container.
 *
 * It goes in the per-turn suffix rather than only the system prompt
 * because a resumed CLI session never re-receives the system prompt and
 * a long conversation drifts away from anything said once at the start.
 * This is the rule that has to hold on turn 200.
 */
static gchar *render_computer_directive_any(ClawtAgentConfig *for_agent);

/*
 * The directive, said right for a codex-cli agent (VENTURE #226).
 * libreclaw starts codex with --sandbox workspace-write, so its own
 * shell and file tools write the workspace and nothing else; a directive
 * telling it they "run on the host" promised reach it does not have, and
 * it spent turns finding out why a write to a mount failed.  Every other
 * provider's text is unchanged.
 */
static gchar *
render_computer_directive(ClawtAgentConfig *for_agent)
{
    static const gchar *const rewrites[][2] = {
        { "Your own bash, read and write tools run on the host, outside it, "
          "which is not where your work belongs.",
          "Your own shell and file tools run on the host inside codex's "
          "workspace-write sandbox -- your workspace is writable, "
          "everything else read-only -- which is not where your work "
          "belongs." },
        { "your own bash, read and write tools run outside that check.",
          "your own shell and file tools run inside codex's workspace-write "
          "sandbox instead: your workspace is writable, everything else is "
          "read-only." },
        { "Your own bash, read and write tools run on the machine clawtilla "
          "is on",
          "Your own shell and file tools run, inside codex's workspace-write "
          "sandbox (your workspace writable, everything else read-only), on "
          "the machine clawtilla is on" },
    };
    gchar *text = render_computer_directive_any(for_agent);
    gsize i;

    if (text == NULL ||
        g_strcmp0(clawt_agent_config_get_string(for_agent, "model.provider"),
                  "codex-cli") != 0)
        return text;

    for (i = 0; i < G_N_ELEMENTS(rewrites); i++) {
        gchar *hit = strstr(text, rewrites[i][0]);

        if (hit != NULL) {
            g_autoptr(GString) out = g_string_new_len(text,
                                                      (gssize)(hit - text));

            g_string_append(out, rewrites[i][1]);
            g_string_append(out, hit + strlen(rewrites[i][0]));
            g_free(text);
            text = g_string_free(g_steal_pointer(&out), FALSE);
        }
    }

    return text;
}

static gchar *
render_computer_directive_any(ClawtAgentConfig *for_agent)
{
    ClawtComputerType type =
        (ClawtComputerType)clawt_agent_config_get_enum(for_agent,
                                                       "computer.type");
    const gchar *id = clawt_agent_config_get_id(for_agent);

    switch (type) {
    case CLAWT_COMPUTER_CONTAINER:
        return g_strdup_printf(
            "[clawtilla] Your computer is the container 'clawt-%s'. Run "
            "every shell command in it with clawtilla_computer_exec. Your "
            "own bash, read and write tools run on the host, outside it, "
            "which is not where your work belongs. Touch the host only "
            "when the user asks, and say so when you do.", id);

    case CLAWT_COMPUTER_VM:
        return g_strdup_printf(
            "[clawtilla] Your computer is the virtual machine 'clawt-%s'. "
            "Run every shell command in it with clawtilla_computer_exec. "
            "Your own bash, read and write tools run on the host, outside "
            "it, which is not where your work belongs. Touch the host "
            "only when the user asks, and say so when you do.", id);

    case CLAWT_COMPUTER_HOST:
        /*
         * No redirection to give -- the host is its computer.  What it
         * needs instead is that this is somebody's real machine, which
         * the confinement mode alone does not convey.
         */
        return g_strdup(
            "[clawtilla] Your computer is the real machine clawtilla runs "
            "on. Confinement applies to clawtilla_computer_exec and will "
            "refuse paths outside it there; your own bash, read and write "
            "tools run outside that check. Every command affects a "
            "machine somebody uses.");

    case CLAWT_COMPUTER_DISTROBOX:
        /*
         * Named rather than left to a default. A distrobox is a
         * container too, so the same redirection applies -- the agent's
         * own bash runs out here, and by default the box has a home of
         * its own that the host tools cannot see.
         */
        return g_strdup_printf(
            "[clawtilla] Your computer is the distrobox 'clawt-%s'. Run "
            "every shell command in it with clawtilla_computer_exec. Your "
            "own bash, read and write tools run on the host, outside it, "
            "which is not where your work belongs. Touch the host only "
            "when the user asks, and say so when you do.", id);

    case CLAWT_COMPUTER_SSH:
        /*
         * The strongest wording of the four, because this is the one
         * backend where the two filesystems look alike. A container's
         * host paths at least differ visibly; another machine running
         * the same distribution does not, so an agent will believe a
         * file it wrote with `write` is over there until something is
         * missing.
         */
        return g_strdup(
            "[clawtilla] Your computer is another machine, reached over "
            "ssh. Run every shell command on it with "
            "clawtilla_computer_exec. Your own bash, read and write tools "
            "run on the machine clawtilla is on -- a DIFFERENT computer "
            "with a different filesystem -- so a file you write with one "
            "is not visible to the other. That machine is not "
            "clawtilla's: it belongs to somebody who is using it.");

    case CLAWT_COMPUTER_DISPLAY:
        /*
         * A virtual display (0.51.0): the commands run on the host, as
         * host's do, but the screen is a private one nobody is sitting
         * at -- which is the point, and what makes it safe to click on.
         */
        return g_strdup(
            "[clawtilla] Your computer is a virtual display on the machine "
            "clawtilla runs on: GUI apps you start appear on a screen of "
            "their own, which nobody else is using. Start them with "
            "clawtilla_display_launch or clawtilla_computer_exec, see them with "
            "clawtilla_display_screenshot and drive them with clawtilla_display_click, "
            "clawtilla_display_type and clawtilla_display_key. Commands still run on a real "
            "machine somebody uses. A person may take the screen; while "
            "they hold it your clicks and keys are refused.");

    case CLAWT_COMPUTER_NONE:
        return NULL;
    }

    /*
     * No default: above, so -Wswitch names the next backend added here.
     * The permissive answer is NULL -- no directive at all -- and a
     * backend that silently got one would be an agent never told its own
     * tools run somewhere else, which is the single most expensive thing
     * this function exists to say.
     */
    return NULL;
}

/*
 * The render itself.  @report says whether a value the render replaces
 * rather than refuses -- session.routing_mode's sender-room in a group
 * room, a bad session.timeout_minutes or session.max_sessions -- is
 * logged.  Only a render somebody is going to use reports: one made to
 * ask whether the agent would render at all (agent set asks twice, then
 * renders for real) would otherwise say the same warning three times.
 */
static gchar *
render_agent(ClawtConfig       *config,
             ClawtAgentConfig  *agent,
             const gchar       *link_socket,
             const gchar       *state_dir,
             gboolean           report,
             GError           **error)
{
    g_autoptr(GString) out = NULL;
    g_autofree gchar *workspace = NULL;
    g_autofree gchar *passthrough = NULL;
    g_auto(GStrv) identity_files = NULL;
    const gchar *name;
    const gchar *system_prompt;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);
    g_return_val_if_fail(agent != NULL, NULL);
    g_return_val_if_fail(link_socket != NULL, NULL);
    g_return_val_if_fail(state_dir != NULL, NULL);

    if (clawt_agent_config_is_shadow(agent)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "agent %s cannot be rendered: %s",
                    clawt_agent_config_get_id(agent),
                    clawt_agent_config_get_shadow_reason(agent));
        return NULL;
    }

    out = g_string_new(NULL);

    /*
     * Said plainly and first, because the natural thing to do with a
     * config file is edit it, and every edit here is silently lost on the
     * next daemon start.
     */
    g_string_append(out,
        "# Generated by clawtilla. Do not edit.\n"
        "#\n"
        "# This file is rendered from the agent's block in clawtilla.yaml\n"
        "# every time the daemon starts or reloads its configuration, so\n"
        "# any change made here is overwritten without warning.\n"
        "#\n");
    g_string_append_printf(out, "# Agent:  %s\n",
                           clawt_agent_config_get_id(agent));
    g_string_append_printf(out, "# Source: %s\n",
                           clawt_config_get_path(config) != NULL
                               ? clawt_config_get_path(config)
                               : "(in memory)");
    g_string_append(out, "\n");

    /* ── agent ── */
    name = clawt_agent_config_get_string(agent, "name");
    workspace = clawt_agent_config_get_workspace(agent);

    g_string_append(out, "agent:\n");
    append_key_value(out, 2, "name",
                     name != NULL ? name : clawt_agent_config_get_id(agent));
    append_key_value(out, 2, "workspace", workspace);

    /*
     * Joined with anything the user set rather than replacing it: a
     * standing rule of ours should not silently discard one of theirs.
     */
    {
        /*
         * A confined agent's account replaces the computer directive
         * (VENTURE #431): that one says its own tools run on the host,
         * and for this agent there are none.
         */
        g_autofree gchar *confined = clawt_workspace_confined_tools_text(agent);
        g_autofree gchar *computer = confined != NULL
            ? g_steal_pointer(&confined) : render_computer_directive(agent);
        g_autofree gchar *directive = NULL;
        /*
         * The memory nudge rides here rather than being a mechanism of
         * its own, so an operator wondering where a line in the prompt
         * came from finds it in `clawtilla config render` beside the
         * computer directive rather than nowhere.  0 means off and
         * produces nothing at all -- an empty reminder in every turn's
         * context is a cost with no instruction in it.
         */
        g_autofree gchar *nudge = clawt_summariser_nudge_text(
            (guint)clawt_agent_config_get_int(agent,
                                              "memories.nudge_turns"));
        const gchar *configured =
            clawt_agent_config_get_string(agent, "prompt_suffix");
        g_autoptr(GString) suffix = g_string_new(NULL);

        /*
         * Said beside the computer directive, because that directive
         * tells a container agent its own tools "run on the host" -- true,
         * and incomplete once they run in a box that holds only part of
         * it.  An agent that knows the box is there reads a missing path
         * as a boundary rather than a broken filesystem, and stops
         * spending turns looking for a file it was never given.
         */
        if (clawt_agent_confine_wanted(agent)) {
            /*
             * A confined agent has no bash, read or write of its own for
             * the box to hold, so it is told only that the box is there.
             */
            const gchar *sandboxed = clawt_agent_confine_tools_wanted(agent)
                ? "[clawtilla] Your CLI runs in a bubblewrap sandbox." :
                "[clawtilla] Your own bash, read and write tools run in a "
                "bubblewrap sandbox. Your workspace, your mounts and your "
                "CLI login are there; /usr and /etc are read-only; /tmp "
                "and your home directory are private and empty otherwise. "
                "A path that is missing is outside what you were given, "
                "not a fault.";

            /*
             * And where it may connect, said for the same reason: a
             * refused connection to the LAN reads as the LAN being down
             * unless the agent knows the gate is there and why.
             */
            const gchar *network = NULL;

            switch ((ClawtRuntimeNetwork)clawt_agent_config_get_enum(
                        agent, "runtime.network")) {
            case CLAWT_RUNTIME_NETWORK_OPEN:
                break;
            case CLAWT_RUNTIME_NETWORK_GATED:
                network =
                    "[clawtilla] Your network goes through clawtilla's "
                    "egress gate (HTTPS_PROXY and HTTP_PROXY are set): "
                    "the public internet is reachable; this machine, the "
                    "LAN, tailnets and cloud metadata are refused unless "
                    "your operator allowed them. A 403 from the gate "
                    "names the address and the reason -- it is a "
                    "boundary, not an outage.";
                break;
            case CLAWT_RUNTIME_NETWORK_NONE:
                network =
                    "[clawtilla] You have no network. Your model provider "
                    "is reached through clawtilla, and nothing else is.";
                break;
            }

            directive = (computer != NULL)
                ? g_strconcat(computer, "\n\n", sandboxed,
                              network != NULL ? "\n\n" : "",
                              network, NULL)
                : g_strconcat(sandboxed, network != NULL ? "\n\n" : "",
                              network, NULL);
        } else {
            directive = g_steal_pointer(&computer);
        }

        if (directive != NULL)
            g_string_append(suffix, directive);

        if (nudge != NULL) {
            if (suffix->len > 0)
                g_string_append(suffix, "\n\n");

            g_string_append(suffix, nudge);
        }

        /*
         * The operator's own text last, because it is the one somebody
         * wrote deliberately and the last thing in the suffix is the
         * last thing the model reads before the message.
         */
        if (configured != NULL) {
            if (suffix->len > 0)
                g_string_append(suffix, "\n\n");

            g_string_append(suffix, configured);
        }

        if (suffix->len > 0)
            append_key_value(out, 2, "prompt_suffix", suffix->str);
    }

    /*
     * The standard set when nothing was configured.
     *
     * The files are scaffolded into every workspace, so leaving this
     * empty produced an agent surrounded by its own identity files with
     * none of them loaded -- which looks exactly like the files being
     * ignored, because they were.  An explicit list still wins, and an
     * inline system_prompt makes the whole thing moot.
     *
     * Asked of the workspace rather than decided here, because the
     * scaffolder needs the same answer: it writes these files, and one
     * of them deciding differently is how a workspace fills up with
     * templates nothing loads.
     */
    identity_files = clawt_workspace_effective_identity_files(agent);

    append_string_list(out, 2, "identity_files", identity_files);

    system_prompt = clawt_agent_config_get_string(agent,
                                                  "persona.system_prompt");
    if (system_prompt != NULL)
        append_key_value(out, 2, "system_prompt", system_prompt);

    g_string_append(out, "\n");

    /* ── ai ── */
    g_string_append(out, "ai:\n");
    /* Disabling the watchdog alone leaves ai-glib's subprocess cap active.
     * Write zero explicitly as well as any user-selected deadline. */
    append_key_int(out, 2, "process_timeout_ms",
                   clawt_agent_config_get_int(agent, "runtime.process_timeout_ms"));
    /* VENTURE #58: the wait for a CLI's own late turn, always explicit. */
    append_key_int(out, 2, "background_wait_ms",
                   clawt_agent_config_get_int(agent, "runtime.background_wait_ms"));
    append_key_value(out, 2, "provider",
                     clawt_agent_config_get_string(agent, "model.provider"));
    append_key_value(out, 2, "model",
                     clawt_agent_config_get_string(agent, "model.model"));
    append_key_value(out, 2, "default_effort",
                     clawt_agent_config_get_string(agent, "model.effort"));
    /*
     * libreclaw 0.40.0's ai.confine_tools (VENTURE #431): the CLI started
     * without its own shell and file tools.  Written only when on, so an
     * agent that never asked renders exactly what it did before; the
     * validator has already disabled an agent whose CLI or computer
     * cannot carry it.
     */
    if (clawt_agent_confine_tools_wanted(agent)) {
        append_key_bool(out, 2, "confine_tools", TRUE);

        /*
         * And the only MCP servers it starts, in place of the workspace's
         * .mcp.json: the workspace is what the agent's computer writes,
         * and a server is a program on this machine.  A libreclaw that
         * does not know the key is not started
         * (clawt_agent_launch_check_libreclaw()).
         */
        if (state_dir != NULL) {
            g_autofree gchar *servers =
                clawt_agent_launch_mcp_path(state_dir);

            append_key_value(out, 2, "mcp_config", servers);
        }
    }
    append_cli_environment(out, agent, state_dir);
    /*
     * The program an acp agent is (libreclaw's ai.command, since 0.28.0),
     * only for that provider: another CLI has nothing to start it with.
     */
    if (g_strcmp0(lc_provider_type_normalize(
                      clawt_agent_config_get_string(agent, "model.provider"),
                      "agent"), "acp") == 0)
        append_key_value(out, 2, "command",
                         clawt_agent_config_get_string(agent,
                                                       "model.command"));
    /*
     * The account travels through the rendered config, not the agent's
     * environment, so an embedded runtime -- which never sees agents.env --
     * logs in as the same account a process runtime would.  Validation has
     * already shadowed an agent whose account it cannot use.
     */
    {
        ClawtConfig *fleet = clawt_agent_config_get_config(agent);
        g_autoptr(ClawtAccountSpec) account = fleet != NULL
            ? clawt_config_get_account(fleet,
                  clawt_agent_config_get_string(agent, "model.account"))
            : NULL;

        if (account != NULL)
            append_key_value(out, 2, "config_dir", account->config_dir);
    }

    /*
     * The fallbacks, each with its account resolved to the directory
     * libreclaw points the CLI at -- the same translation as the agent's
     * own account above, for the same reason.  Validation has already
     * refused a list with an unknown account or another sign-in to a
     * subscription the agent uses, so what reaches here is what
     * libreclaw will accept; pay_per_use goes with it so libreclaw's own
     * check reaches the same answer rather than dropping the entry.
     */
    {
        ClawtConfig *fleet = clawt_agent_config_get_config(agent);
        g_autoptr(GPtrArray) fallbacks = clawt_agent_config_get_fallbacks(agent);
        guint i;

        if (fallbacks->len > 0)
            g_string_append(out, "  fallbacks:\n");

        for (i = 0; i < fallbacks->len; i++) {
            const ClawtModelFallback *entry = g_ptr_array_index(fallbacks, i);
            g_autoptr(ClawtAccountSpec) account = fleet != NULL
                ? clawt_config_get_account(fleet, entry->account)
                : NULL;

            g_string_append(out, "    - ");
            append_key_value(out, 0, "provider", entry->provider);
            append_key_value(out, 6, "model", entry->model);

            if (account != NULL) {
                append_key_value(out, 6, "config_dir", account->config_dir);
                if (account->pay_per_use)
                    append_key_bool(out, 6, "pay_per_use", TRUE);
            }
        }
    }

    /*
     * The Claude settings: the PreToolUse hook that puts the CLI's own
     * tools through the agent's action rules, and the environment that
     * turns Claude Code's background tasks off (#36) -- named on the same
     * condition that writes the file.  background_wait_ms above stays as
     * the safety net for whatever still leaves work open.
     */
    {
        gboolean settings_wanted =
            clawt_workspace_agent_needs_claude_settings(agent) &&
            state_dir != NULL;
        ClawtRefusedDrafts refused = (ClawtRefusedDrafts)
            clawt_agent_config_get_enum(agent, "model.refused_drafts");

        /* One `claude:` for both: YAML keeps only the last of two. */
        if (settings_wanted || refused != CLAWT_REFUSED_DRAFTS_KEEP)
            g_string_append(out, "  claude:\n");

        if (settings_wanted) {
            g_autofree gchar *settings =
                clawt_agent_launch_settings_path(agent, state_dir);

            append_key_value(out, 4, "settings_path", settings);
        }

        /*
         * Whatever the provider is, since a fallback may be claude-code.
         * Left out for the default, so an agent that never asked renders
         * exactly what it did before (VENTURE #930).
         */
        if (refused != CLAWT_REFUSED_DRAFTS_KEEP)
            append_key_value(out, 4, "refused_drafts",
                             clawt_refused_drafts_nick(refused));
    }
    g_string_append(out, "\n");

    /*
     * Per-agent session and database paths.
     *
     * These must differ per agent even when two agents run embedded in one
     * process: sharing a persist_dir would let one agent resume another's
     * session, which looks like the model hallucinating a conversation it
     * never had.
     */
    {
        g_autofree gchar *sessions = g_build_filename(state_dir, "sessions",
                                                      NULL);
        g_autofree gchar *database = clawt_usage_database_path(state_dir);

        g_string_append(out, "session:\n");
        append_key_value(out, 2, "persist_dir", sessions);

        /*
         * How many context windows the agent is, rendered from
         * `agents.session.routing_mode`.
         *
         * libreclaw has read `session.routing_mode` for as long as it
         * has had a router, and clawtilla had never written it -- so
         * the partitioning was unconfigurable from the fleet, and the
         * one agent whose job is carrying an operator's intent across
         * conversations could not be made one conversation.  Written
         * even at the default, for the same reason as the watchdog
         * below: a config that states the value is a config somebody
         * can read the answer out of.
         *
         * The value is a nickname straight off libreclaw's own enum
         * (the schema's enum_type *is* lc_routing_mode_get_type), so
         * the two ends cannot drift apart -- a mode added there shows
         * up here with no list to update.
         */
        {
            const gchar *mode = clawt_agent_config_get_string(
                agent, "session.routing_mode");

            /*
             * Except that `sender-room` cannot be honoured for a member
             * of a group room, and saying so beats writing it.
             *
             * That mode gives an agent a session per counterparty *in
             * the same room*, and every piece of clawtilla's per-room
             * turn state is keyed on the room alone -- the typing
             * indicator carries the room and not the session, so the
             * daemon cannot tell those turns apart at all.  The second
             * one to start would run holding the first one's depth,
             * origin and task, and the first to finish would settle
             * both.
             *
             * Reported and replaced rather than refused: refusing would
             * shadow the agent and take it out of the fleet over a
             * setting, and this is a fleet edited by hand where
             * half-built states are ordinary.  Reported rather than
             * silently replaced, because an explicit value quietly
             * ignored is the worst of the three.
             */
            if (g_strcmp0(mode, "sender-room") == 0 &&
                clawt_config_agent_is_in_a_group_room(
                    config, clawt_agent_config_get_id(agent))) {
                if (report)
                    g_warning("agent %s: session.routing_mode: sender-room "
                              "cannot be used by a member of a room with more "
                              "than two members -- it gives one agent a "
                              "session per speaker in the same room, which "
                              "the daemon's per-room turn state cannot tell "
                              "apart. Using room instead; set it explicitly "
                              "to silence this.",
                              clawt_agent_config_get_id(agent));
                mode = "room";
            }

            append_key_value(out, 2, "routing_mode", mode);
        }

        /* Both watchdogs are opt-in. Write the resolved budget explicitly
         * so generated configs state the policy, including disabled zero.
         * The daemon measures inactivity; libreclaw measures duration.
         *
         * Widened by runtime.busy_max_seconds while the busy check is on.
         * libreclaw's watchdog counts total duration, so at the bare
         * budget it would cut the very build the daemon has just decided
         * is working -- the daemon's check would keep a turn alive that
         * the inner one then kills, and the feature would do nothing
         * anywhere but in a test.  A busy check with no ceiling has no
         * longest turn to write, so the inner cap is off with it: the
         * daemon's activity watch is the one still standing. */
        {
            gint64 budget = MAX(clawt_agent_config_get_int(
                                    agent, "runtime.turn_timeout_seconds"),
                                0);
            gint64 busy = clawt_agent_config_get_int(
                agent, "runtime.busy_cpu_percent");
            gint64 ceiling = clawt_agent_config_get_int(
                agent, "runtime.busy_max_seconds");

            /* An embedded agent has no tree of its own to measure. */
            if (budget > 0 && busy > 0 &&
                clawt_agent_config_get_enum(agent, "runtime.type") ==
                    CLAWT_RUNTIME_PROCESS)
                budget = (ceiling > 0)
                    ? MIN(budget + ceiling, (gint64)G_MAXINT) : 0;

            append_key_int(out, 2, "watchdog_timeout_seconds", budget);
        }

        /*
         * Idle-timeout on the session itself, rendered from
         * `agents.session.timeout_minutes`.
         *
         * Written even at the default, for the same reason as the
         * watchdog above: a config that states the value is one
         * somebody can read the answer out of. -1 has to be rendered
         * explicitly too, since -1 is what tells libreclaw to never
         * expire the session, and leaving the key out would restore
         * whatever libreclaw's own default is instead.
         *
         * libreclaw's lc_session_manager_new() takes only a positive
         * number of minutes or -1
         * (g_return_val_if_fail(timeout_minutes > 0 ||
         * timeout_minutes == -1)), and clawt_config_validate() -- what
         * `clawtilla config validate` and the config.validate IPC call
         * -- is not run by the daemon on load or reload, so a bad value
         * can reach here regardless of that check. Reported and
         * replaced rather than refused, for the same reason as
         * session.routing_mode's sender-room case above: refusing would
         * shadow the agent and take it out of the fleet over a setting,
         * and a brand-new agent has no previous config.yaml to fall
         * back on. Reported rather than silently replaced, because an
         * explicit value quietly ignored is the worst of the three.
         */
        {
            gint64 timeout_minutes = clawt_agent_config_get_int(
                agent, "session.timeout_minutes");

            if (timeout_minutes != -1 && timeout_minutes <= 0) {
                if (report)
                    g_warning("agent %s: session.timeout_minutes: %"
                              G_GINT64_FORMAT " is not a positive number of "
                              "minutes or -1 (never expire), which "
                              "libreclaw's session manager refuses. Using "
                              "%d instead; fix it in the config to silence "
                              "this.", clawt_agent_config_get_id(agent),
                              timeout_minutes,
                              CLAWT_SESSION_TIMEOUT_MINUTES_DEFAULT);
                timeout_minutes = CLAWT_SESSION_TIMEOUT_MINUTES_DEFAULT;
            }

            append_key_int(out, 2, "timeout_minutes", timeout_minutes);
        }

        /*
         * How many sessions libreclaw keeps live, rendered from
         * `agents.session.max_sessions` -- written at the default too,
         * for the reason the two above are.
         *
         * lc_session_manager_new() takes only a positive count, into a
         * gint, and libreclaw's own getter turns anything else into its
         * default without a word; reported and replaced here instead,
         * for the reason session.timeout_minutes is: validate is not run
         * on load or reload, and refusing would take the agent out of
         * the fleet over a setting.
         */
        {
            gint64 max_sessions = clawt_agent_config_get_int(
                agent, "session.max_sessions");

            if (max_sessions <= 0 || max_sessions > G_MAXINT) {
                if (report)
                    g_warning("agent %s: session.max_sessions: %"
                              G_GINT64_FORMAT " is not a positive number of "
                              "sessions libreclaw's session manager can take. "
                              "Using %d instead; fix it in the config to "
                              "silence this.", clawt_agent_config_get_id(agent),
                              max_sessions, CLAWT_SESSION_MAX_SESSIONS_DEFAULT);
                max_sessions = CLAWT_SESSION_MAX_SESSIONS_DEFAULT;
            }

            append_key_int(out, 2, "max_sessions", max_sessions);
        }

        /*
         * The three limits on messages waiting for a session slot and on
         * parked conversations, rendered from `agents.session.<key>` --
         * written at the default too.  libreclaw reads each as a
         * non-negative gint and returns its default for a negative one
         * without a word; reported and replaced here instead, for the
         * reason session.max_sessions is.  0 is a real value for all
         * three, so only a negative or too-large one is replaced.
         */
        {
            static const struct {
                const gchar *key;
                gint64       fallback;
            } waiting[] = {
                { "max_wait_queue_depth",
                  CLAWT_SESSION_MAX_WAIT_QUEUE_DEPTH_DEFAULT },
                { "max_queue_wait_seconds",
                  CLAWT_SESSION_MAX_QUEUE_WAIT_SECONDS_DEFAULT },
                { "max_parked", CLAWT_SESSION_MAX_PARKED_DEFAULT }
            };
            guint k;

            for (k = 0; k < G_N_ELEMENTS(waiting); k++) {
                g_autofree gchar *schema_key = g_strdup_printf(
                    "session.%s", waiting[k].key);
                gint64 value = clawt_agent_config_get_int(agent, schema_key);

                if (value < 0 || value > G_MAXINT) {
                    if (report)
                        g_warning("agent %s: %s: %" G_GINT64_FORMAT
                                  " is not a whole number from 0 to %d "
                                  "libreclaw can take. Using %"
                                  G_GINT64_FORMAT " instead; fix it in the "
                                  "config to silence this.",
                                  clawt_agent_config_get_id(agent),
                                  schema_key, value, G_MAXINT,
                                  waiting[k].fallback);
                    value = waiting[k].fallback;
                }

                append_key_int(out, 2, waiting[k].key, value);
            }
        }

        g_string_append(out, "\n");

        /*
         * Written to where libreclaw actually puts it, which is inside
         * persist_dir rather than beside it.  The sqlite backend builds
         * the filename from `session.persist_dir` and never reads this
         * key, so a different value here would be a line in every
         * agent's config naming a file that does not exist -- which is
         * exactly how `/reset` came to look in the wrong place.
         */
        g_string_append(out, "database:\n");
        append_key_value(out, 2, "path", database);
        g_string_append(out, "\n");

    }

    /* ── channels ── */
    {
        /*
         * Built on its own so the passthrough's channels can be merged
         * into it before it reaches the document -- the collision check
         * reads the text that was *emitted* rather than a list of what
         * the renderers write, and a hand-maintained list of an option's
         * keys is exactly what drifts.
         */
        g_autoptr(GString) channels = g_string_new("channels:\n");
        g_autoptr(GHashTable) blocks = NULL;
        g_autoptr(GHashTable) merged_keys = NULL;

    {
        g_autoptr(GPtrArray) bindings =
            clawt_integration_resolve_for_agent(config, agent);
        ClawtIntegrationBinding *matrix_binding =
            clawt_integration_find_binding(bindings, "matrix");

        /*
         * The Matrix channel's encryption keys, before anything of it is
         * written: a value libreclaw would refuse, and the channel on a
         * runtime that does not have it (VENTURE #475).
         */
        if (matrix_binding != NULL &&
            !clawt_integration_matrix_check(matrix_binding, error))
            return NULL;

        if (!check_matrix_runtime(config, agent, error))
            return NULL;

        render_clawtilla_channel(channels, agent, link_socket, state_dir,
            matrix_binding != NULL);

        g_autofree gchar *matrix_token =
            g_build_filename(state_dir, "credentials",
                             "matrix_credentials.json", NULL);
        g_autofree gchar *imap =
            g_build_filename(state_dir, "credentials",
                             "imap_credentials.json", NULL);
        g_autofree gchar *smtp =
            g_build_filename(state_dir, "credentials",
                             "smtp_credentials.json", NULL);

        render_matrix_channel(channels, config,
                              clawt_integration_find_binding(bindings,
                                                             "matrix"),
                              matrix_token);
        render_email_channel(channels,
                             clawt_integration_find_binding(bindings, "email"),
                             imap, smtp);
        render_webhook_channel(channels,
                               clawt_integration_find_binding(bindings,
                                                              "webhook"));

        /*
         * channels.local owns stdin and stdout.  Two agents in one process
         * would fight over the terminal, and an agent started by the daemon
         * has no terminal at all, so it is only ever rendered when asked for
         * explicitly.
         */
        if (clawt_integration_find_binding(bindings, "local") != NULL) {
            g_string_append(channels, "  local:\n");
            append_key_bool(channels, 4, "enabled", TRUE);
        }

        if (clawt_integration_find_binding(bindings, "cmacs") != NULL) {
            g_string_append(channels, "  cmacs:\n");
            append_key_bool(channels, 4, "enabled", TRUE);
        }
    }

        /*
         * ...and whatever the passthrough declares under `channels:`,
         * merged into the blocks above rather than refused wholesale.
         * Refusing the section is what made
         * `channels.webhook.endpoints` -- the routing without which the
         * webhook listener receives nothing useful -- impossible to
         * express at all.
         */
        {
            /*
             * Held, because get_raw_yaml() generates a fresh string on
             * every call -- it is transfer-full, and passing it straight
             * in leaks one per agent per render.
             */
            g_autofree gchar *raw =
                clawt_agent_config_get_raw_yaml(agent, "libreclaw");

            blocks = passthrough_channels(raw, &merged_keys, NULL);
        }

        if (!merge_passthrough_channels(channels, blocks, merged_keys,
                                        error))
            return NULL;

        g_string_append(channels, "\n");
        g_string_append(out, channels->str);
    }

    /*
     * Passthrough last, so it wins.
     *
     * clawtilla does not model every libreclaw option and never will.
     * Copying the subtree across verbatim means a libreclaw setting
     * clawtilla has not heard of is still reachable, without waiting for
     * clawtilla to grow a schema entry for it.
     */
    passthrough = clawt_agent_config_get_raw_yaml(agent, "libreclaw");

    /*
     * A passthrough block that redeclares a section clawtilla already
     * rendered would win outright: YAML keeps the last of two identical
     * top-level keys, so a stray `session:` here silently deleted the
     * per-agent persist_dir -- and two agents sharing a persist_dir means
     * one resuming the other's conversation, which reads as the model
     * hallucinating a history it never had.
     */
    if (passthrough != NULL && *passthrough != '\0') {
        /*
         * `channels:` is deliberately not here any more: it is merged
         * per channel above, key by key, because the collision hazard is
         * per key rather than per section -- and refusing the whole
         * section made libreclaw's webhook routing unexpressible.  The
         * five that remain are single blocks clawtilla owns outright:
         * `skills:` by leaving it out.  libreclaw's own skills are
         * switched on by one key of it, and an agent's skills are
         * clawtilla's library, read by its CLI.
         */
        static const gchar *const rendered_sections[] = {
            "agent:", "ai:", "session:", "database:", "skills:", NULL
        };
        g_auto(GStrv) lines = g_strsplit(passthrough, "\n", -1);
        gsize i;

        for (i = 0; lines[i] != NULL; i++) {
            gsize j;

            for (j = 0; rendered_sections[j] != NULL; j++) {
                if (!g_str_has_prefix(lines[i], rendered_sections[j]))
                    continue;

                /*
                 * The agent is not named here.  Everything that surfaces
                 * this error -- the daemon's warning, the reload's list
                 * of refusals, `config render` -- already knows which
                 * agent it asked about and says so, and saying it twice
                 * read as "chief: chief: the libreclaw: block ...".
                 */
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "the libreclaw: block redeclares '%s', which "
                            "clawtilla renders itself; the two would "
                            "collide and clawtilla's would be discarded",
                            rendered_sections[j]);
                return NULL;
            }
        }
    }

    if (passthrough != NULL && *passthrough != '\0') {
        /*
         * Without its `channels:`, which went into the block above.
         * Left here as well it would be a second top-level `channels:`
         * and YAML keeps the last -- which is the exact collision the
         * whole-section refusal existed to prevent, reintroduced by the
         * fix for it.
         */
        g_autofree gchar *rest = passthrough_without_channels(passthrough);

        if (rest != NULL && *rest != '\0') {
            g_string_append(out,
                "# ── Passthrough from the agent's `libreclaw:` block ──\n");
            append_block(out, 0, rest);
        }
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}

gchar *
clawt_config_render_agent(ClawtConfig       *config,
                          ClawtAgentConfig  *agent,
                          const gchar       *link_socket,
                          const gchar       *state_dir,
                          GError           **error)
{
    return render_agent(config, agent, link_socket, state_dir, TRUE, error);
}

gboolean
clawt_config_render_agent_check(ClawtConfig       *config,
                                ClawtAgentConfig  *agent,
                                const gchar       *link_socket,
                                const gchar       *state_dir,
                                GError           **error)
{
    g_autofree gchar *rendered = NULL;

    rendered = render_agent(config, agent, link_socket, state_dir, FALSE,
                            error);

    return rendered != NULL;
}

gboolean
clawt_config_plan_agent_files(ClawtConfig       *config,
                              ClawtAgentConfig  *agent,
                              const gchar       *link_socket,
                              ClawtFilePlan     *plan,
                              gchar            **out_config_path,
                              GError           **error)
{
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *credentials_dir = NULL;
    g_autofree gchar *secrets_dir = NULL;
    g_autofree gchar *config_path = NULL;
    g_autofree gchar *rendered = NULL;
    const gchar *agent_id;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), FALSE);
    g_return_val_if_fail(agent != NULL, FALSE);
    g_return_val_if_fail(link_socket != NULL, FALSE);
    g_return_val_if_fail(plan != NULL, FALSE);

    agent_id = clawt_agent_config_get_id(agent);
    state_dir = clawt_config_agent_state_dir(config, agent_id);

    /*
     * A bare file reference resolves against secrets.dir, which is what
     * the schema has always said it does.  Passing NULL meant it resolved
     * against whatever directory the daemon happened to be started in.
     */
    secrets_dir = clawt_config_get_path_value(config, "secrets.dir");

    /*
     * The YAML first: it is pure, and a render the config refuses (a
     * passthrough block colliding with a section clawtilla writes) is
     * refused here, at once, before anything is planned -- the refusal
     * reaches the caller synchronously, as it always did.  The paths it
     * names are computed, not read, so it does not need the files below
     * to exist yet.
     */
    rendered = clawt_config_render_agent(config, agent, link_socket,
                                         state_dir, error);
    if (rendered == NULL)
        return FALSE;

    /*
     * One group: as before, the first write that fails stops the rest,
     * and the agent is reported as refused.
     */
    {
        g_autofree gchar *prefix = g_strdup_printf("agent %s: ", agent_id);

        clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_REFUSE,
                                    prefix);
    }

    clawt_workspace_plan_roots(agent, plan);
    clawt_file_plan_ensure_dir(plan, state_dir, 0700);

    /*
     * The workspace and its identity files, created before anything
     * tries to read them.  Existing files are left alone, so this is
     * safe to run on every start -- which is when it runs, because an
     * agent that was created before a file joined the standard set
     * should get it too rather than staying a version behind.
     */
    if (!clawt_workspace_plan_scaffold(agent, NULL, plan, error))
        return FALSE;

    /*
     * The .mcp.json that puts clawtilla's tools into the agent's
     * session. Written on every start because it carries the daemon's
     * socket and the token path, and a stale one points at nothing.
     */
    {
        /*
         * The agent's own socket, never the operator's daemon.socket:
         * every client the CLI starts from this file runs as the agent,
         * inside its box when it is confined, and the operator socket
         * would let it send any verb as the operator.  Computed from the
         * config rather than passed in: that is where the daemon gets
         * the path it listens on, so the two can never disagree about
         * where an agent should dial.
         */
        g_autofree gchar *ipc_socket = clawt_config_agent_socket_path(
            config, clawt_agent_config_get_id(agent));

        if (!clawt_workspace_plan_mcp_config(config, agent, ipc_socket,
                                             state_dir, plan, error))
            return FALSE;

        /*
         * And the paragraph that tells the agent what those servers are,
         * which has to happen here rather than at scaffold time: the
         * scaffolder only writes files that are missing, so an agent
         * given a Matrix account today would never be told about it.
         */
        clawt_workspace_plan_tools_org(config, agent, plan);
    }

    credentials_dir = g_build_filename(state_dir, "credentials", NULL);
    clawt_file_plan_ensure_dir(plan, credentials_dir, 0700);

    /*
     * The link token, created once and then left alone.
     *
     * Regenerating it on every render would lock out an agent that is
     * already connected -- it read the file at start and has no reason to
     * look again.  The socket's own permissions are the first line here;
     * the token stops one agent on this machine claiming another's
     * identity and reading its mail.
     */
    {
        g_autofree gchar *token_path = g_build_filename(state_dir, "token",
                                                        NULL);

        clawt_file_plan_token(plan, token_path);
    }

    /*
     * The agent's own `credentials:` block.
     *
     * These were declared in the schema, documented as "written to
     * credential files at 0600", and then never resolved by anything --
     * so an agent configured with {env: ANTHROPIC_API_KEY} started
     * cleanly and simply had no key.  Each one is now written to a file
     * AND passed to the child as an environment variable named after the
     * key in upper case, because a provider CLI wants the variable and
     * anything file-based wants the path.
     */
    {
        g_autoptr(GHashTable) credentials =
            clawt_agent_config_get_credentials(agent);
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        /*
         * A key the broker holds is not written here at all.  This
         * directory is inside the agent's state directory, which a
         * confined agent's box binds read-write -- so a key written to a
         * file in it is a key the agent can read, and brokering it
         * would protect nothing.  Planned by name, from the same
         * function the runtime uses, over the same names -- env: and
         * credentials both, so a cleartext base URL in env: keeps the
         * file here exactly when the runtime keeps the key unbrokered.
         */
        g_autoptr(GHashTable) names = clawt_agent_config_broker_names(agent);
        g_autoptr(ClawtEgressBrokerPlan) broker = NULL;
        guint timeout = (guint)clawt_config_get_int(
            config, "secrets.command_timeout_seconds");

        broker = clawt_egress_broker_plan(
            names, clawt_agent_config_get_string(agent, "model.provider"),
            clawt_agent_confine_wanted(agent)
            ? (ClawtRuntimeNetwork)clawt_agent_config_get_enum(
                  agent, "runtime.network")
            : CLAWT_RUNTIME_NETWORK_OPEN,
            NULL);

        /*
         * What an earlier render wrote for a key, an account or a scope
         * that is gone since goes first, so a credential that cannot be
         * fetched below does not leave the old ones behind as well.
         */
        plan_prune_credentials(config, agent, credentials, broker,
                               credentials_dir, plan);

        g_hash_table_iter_init(&iter, credentials);

        while (g_hash_table_iter_next(&iter, &key, &value)) {
            g_autofree gchar *path = g_build_filename(credentials_dir, key,
                                                      NULL);
            g_autofree gchar *upper = g_ascii_strup(key, -1);
            g_autofree gchar *what = NULL;

            if (clawt_egress_broker_plan_is_brokered(broker, upper)) {
                clawt_file_plan_remove(plan, path);
                continue;
            }

            /* Resolved by the worker: a reference may run a command. */
            what = g_strdup_printf("credentials.%s", (const gchar *)key);
            clawt_file_plan_secret(plan, path, value, secrets_dir, timeout,
                                   what, NULL, NULL);
        }
    }

    {
        g_autoptr(GPtrArray) bindings =
            clawt_integration_resolve_for_agent(config, agent);
        ClawtIntegrationBinding *matrix =
            clawt_integration_find_binding(bindings, "matrix");
        ClawtIntegrationBinding *email =
            clawt_integration_find_binding(bindings, "email");
        const gchar *username = (email != NULL)
            ? clawt_integration_binding_get_string(email, "username")
            : NULL;

        if (!plan_secret_file(config, matrix, "access_token",
                              secrets_dir, credentials_dir,
                              "matrix_credentials.json",
                              "access_token", plan, error))
            return FALSE;

        plan_login_file(config, email, username, "password",
                        secrets_dir, credentials_dir,
                        "imap_credentials.json", plan);

        /*
         * The same login for both directions unless the config separates
         * them. libreclaw wants two files; making the user say the same
         * password twice would be a worse answer than writing it twice.
         */
        plan_login_file(config, email, username, "password",
                        secrets_dir, credentials_dir,
                        "smtp_credentials.json", plan);
    }

    /*
     * Left alone when it already says this: a fleet render rewrote every
     * agent's config.yaml, unchanged, on every verb that changes the
     * fleet -- 500 fsyncs on a 500-agent fleet for one agent.set.
     */
    config_path = clawt_agent_launch_config_path(agent, state_dir);
    clawt_file_plan_write(plan, config_path, rendered, 0600, TRUE, 0);

    /* One of the two is read; the other would be found first, or wrong. */
    {
        g_autofree gchar *beside = g_build_filename(state_dir, "config.yaml",
                                                    NULL);
        g_autofree gchar *launch = clawt_agent_launch_dir(state_dir);
        g_autofree gchar *apart = g_build_filename(launch, "config.yaml",
                                                   NULL);

        clawt_file_plan_remove(plan,
                               g_strcmp0(config_path, beside) == 0 ? apart
                                                                   : beside);
    }

    if (out_config_path != NULL)
        *out_config_path = g_steal_pointer(&config_path);

    return TRUE;
}

gboolean
clawt_config_write_agent_files(ClawtConfig       *config,
                               ClawtAgentConfig  *agent,
                               const gchar       *link_socket,
                               gchar            **out_config_path,
                               GError           **error)
{
    g_autoptr(ClawtFilePlan) plan = NULL;
    g_autofree gchar *config_path = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), FALSE);
    g_return_val_if_fail(agent != NULL, FALSE);
    g_return_val_if_fail(link_socket != NULL, FALSE);

    plan = clawt_file_plan_new(clawt_agent_config_get_id(agent));

    if (!clawt_config_plan_agent_files(config, agent, link_socket, plan,
                                       &config_path, error))
        return FALSE;

    if (!clawt_file_plan_run(g_steal_pointer(&plan), NULL, error))
        return FALSE;

    if (out_config_path != NULL)
        *out_config_path = g_steal_pointer(&config_path);

    return TRUE;
}
