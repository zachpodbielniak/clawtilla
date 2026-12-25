/*
 * daemon-teardown.c - A removal the daemon did not get to finish
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent leaves the configuration before its machine and files are
 * destroyed, because a refused save must destroy nothing.  A daemon that
 * stopped between the two left a container, a guest or a directory that
 * nothing pointed at any more (VENTURE #1014).  So what a removal is about
 * to destroy is written to `<state_dir>/teardowns/<id>.yaml` first, struck
 * off as it goes, and finished at the next start.
 *
 * Nothing here is deleted on a guess:
 *
 * - only what a record names, and only under the roots the configuration
 *   has *now*, with clawt_remove_tree()'s own check;
 * - nothing at all once an agent has that id again: what is there is its;
 * - a machine that could not be asked about is not a machine that is gone,
 *   so its record stays for the next start and the log says so.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <yaml-glib.h>
#include <glib/gstdio.h>

#define RECORD_SUFFIX ".yaml"

typedef struct {
    ClawtDaemon *daemon;        /* owned */
    gchar       *agent_id;
    gchar       *workspace;     /* NULL when its files stay */
} Resume;

static void
resume_free(gpointer data)
{
    Resume *resume = data;

    g_object_unref(resume->daemon);
    g_free(resume->agent_id);
    g_free(resume->workspace);
    g_free(resume);
}

static gchar *
records_dir(ClawtDaemon *self)
{
    return g_build_filename(self->state_dir, "teardowns", NULL);
}

static gchar *
record_path(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *dir = records_dir(self);
    g_autofree gchar *name = g_strconcat(agent_id, RECORD_SUFFIX, NULL);

    return g_build_filename(dir, name, NULL);
}

static gchar *
agent_state_dir(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *root = clawt_config_get_path_value(self->config,
                                                         "daemon.state_dir");

    return root != NULL ? g_build_filename(root, "agents", agent_id, NULL)
                        : NULL;
}

/* ── The record ──────────────────────────────────────────────────── */

static gboolean
record_write(ClawtDaemon *self, const gchar *agent_id, YamlNode *root,
             GError **error)
{
    g_autoptr(YamlGenerator) generator = yaml_generator_new();
    g_autofree gchar *dir = records_dir(self);
    g_autofree gchar *path = record_path(self, agent_id);
    g_autofree gchar *text = NULL;

    yaml_generator_set_root(generator, root);
    text = yaml_generator_to_data(generator, NULL, error);

    /* Durable: what follows it is the entry leaving the configuration. */
    return text != NULL && clawt_ensure_dir(dir, 0700, error) &&
           g_file_set_contents_full(path, text, -1,
                                    G_FILE_SET_CONTENTS_CONSISTENT |
                                    G_FILE_SET_CONTENTS_DURABLE,
                                    0600, error);
}

/* (transfer full): the record's mapping, or %NULL with @error set. */
static YamlNode *
record_read(ClawtDaemon *self, const gchar *agent_id, GError **error)
{
    g_autofree gchar *path = record_path(self, agent_id);
    g_autofree gchar *text = NULL;
    g_autoptr(YamlParser) parser = yaml_parser_new();
    YamlNode *root;
    YamlMapping *map;

    if (!g_file_get_contents(path, &text, NULL, error) ||
        !yaml_parser_load_from_data(parser, text, -1, error))
        return NULL;

    root = yaml_parser_get_root(parser);
    if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING ||
        g_strcmp0(yaml_mapping_get_string_member(yaml_node_get_mapping(root),
                                                 "agent"), agent_id) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_PARSE,
                    "it is not a record of '%s'", agent_id);
        return NULL;
    }

    map = yaml_node_get_mapping(root);
    if (yaml_mapping_get_mapping_member(map, "computer") == NULL &&
        yaml_mapping_get_mapping_member(map, "files") == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_PARSE,
                            "it names nothing to remove");
        return NULL;
    }

    return yaml_node_ref(root);
}

/*
 * The settings that say which machine it is: `computer.type` and the
 * scalars of that type's own section, walked from the schema.  Never a
 * secret, and no lists -- a mount or a package says nothing about what to
 * destroy.  The type is the machine's own: the configuration may have been
 * given another since the agent started.
 */
static YamlNode *
computer_node(ClawtAgentConfig *config, ClawtComputer *computer)
{
    YamlNode *node = yaml_node_new_mapping(NULL);
    YamlMapping *map = yaml_node_get_mapping(node);
    const gchar *type = clawt_enum_to_nick(
        CLAWT_TYPE_COMPUTER_TYPE,
        clawt_computer_get_computer_type(computer));
    g_autofree gchar *section = g_strdup_printf("computer.%s.", type);
    const ClawtSchemaEntry *entries;
    gsize count = 0;
    gsize i;

    yaml_mapping_set_string_member(map, "computer.type", type);
    entries = clawt_config_schema_get(&count);

    for (i = 0; i < count; i++) {
        const gchar *key = clawt_config_schema_agent_name(&entries[i]);
        g_autofree gchar *value = NULL;

        if (key == NULL || !g_str_has_prefix(key, section))
            continue;

        switch (entries[i].type) {
        case CLAWT_SCHEMA_STRING:
        case CLAWT_SCHEMA_PATH:
            value = g_strdup(clawt_agent_config_get_string(config, key));
            break;
        case CLAWT_SCHEMA_ENUM:
            value = g_strdup(clawt_enum_to_nick(
                entries[i].enum_type(),
                clawt_agent_config_get_enum(config, key)));
            break;
        case CLAWT_SCHEMA_BOOLEAN:
            value = g_strdup(clawt_agent_config_get_boolean(config, key)
                                 ? "true" : "false");
            break;
        case CLAWT_SCHEMA_INT:
            value = g_strdup_printf(
                "%" G_GINT64_FORMAT,
                (gint64)clawt_agent_config_get_int(config, key));
            break;
        case CLAWT_SCHEMA_SECTION:
        case CLAWT_SCHEMA_DOUBLE:
        case CLAWT_SCHEMA_STRING_LIST:
        case CLAWT_SCHEMA_SECRET:
        case CLAWT_SCHEMA_MAPPING:
        case CLAWT_SCHEMA_LIST_OF:
            break;
        }

        if (value != NULL)
            yaml_mapping_set_string_member(map, key, value);
    }

    return node;
}

gboolean
clawt_daemon_teardown_record(ClawtDaemon *self, ClawtAgentConfig *config,
                             ClawtComputer *computer, gboolean files,
                             GError **error)
{
    const gchar *agent_id = clawt_agent_config_get_id(config);
    g_autoptr(YamlNode) root = NULL;
    YamlMapping *map;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(clawt_is_valid_id(agent_id), FALSE);

    /* Never started: there is no state directory, and no next start. */
    if (self->state_dir == NULL)
        return TRUE;

    if (computer != NULL && !clawt_computer_type_has_machine(
                                clawt_computer_get_computer_type(computer)))
        computer = NULL;
    if (computer == NULL && !files)
        return TRUE;

    root = yaml_node_new_mapping(NULL);
    map = yaml_node_get_mapping(root);
    yaml_mapping_set_string_member(map, "agent", agent_id);

    if (computer != NULL) {
        g_autoptr(YamlNode) node = computer_node(config, computer);

        yaml_mapping_set_member(map, "computer", node);
    }

    if (files) {
        g_autoptr(YamlNode) node = yaml_node_new_mapping(NULL);
        g_autofree gchar *workspace = clawt_agent_config_get_workspace(config);
        g_autofree gchar *state = agent_state_dir(self, agent_id);

        if (workspace != NULL)
            yaml_mapping_set_string_member(yaml_node_get_mapping(node),
                                           "workspace", workspace);
        if (state != NULL)
            yaml_mapping_set_string_member(yaml_node_get_mapping(node),
                                           "state_dir", state);
        yaml_mapping_set_member(map, "files", node);
    }

    if (!record_write(self, agent_id, root, error)) {
        g_prefix_error(error, "what the removal of '%s' destroys could not "
                              "be written down first: ", agent_id);
        return FALSE;
    }

    return TRUE;
}

void
clawt_daemon_teardown_forget(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *path = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->state_dir == NULL || !clawt_is_valid_id(agent_id))
        return;

    path = record_path(self, agent_id);
    if (g_unlink(path) != 0 && errno != ENOENT)
        g_warning("%s could not be removed: %s", path, g_strerror(errno));
}

void
clawt_daemon_teardown_adopted(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *path = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->state_dir == NULL || !clawt_is_valid_id(agent_id))
        return;

    path = record_path(self, agent_id);
    if (!g_file_test(path, G_FILE_TEST_EXISTS))
        return;

    g_message("agent %s is in the configuration again, so what its earlier "
              "removal left is its own and nothing of it is removed",
              agent_id);
    clawt_daemon_teardown_forget(self, agent_id);
}

/* Strikes @part off the record, which goes with its last one. */
static void
record_strike(ClawtDaemon *self, const gchar *agent_id, const gchar *part)
{
    g_autoptr(YamlNode) root = NULL;
    g_autoptr(GError) error = NULL;
    YamlMapping *map;

    if (self->state_dir == NULL)
        return;

    /* None, or none that can be read: there is nothing to strike. */
    root = record_read(self, agent_id, NULL);
    if (root == NULL)
        return;

    map = yaml_node_get_mapping(root);
    if (yaml_mapping_has_member(map, part))
        yaml_mapping_remove_member(map, part);

    if (!yaml_mapping_has_member(map, "computer") &&
        !yaml_mapping_has_member(map, "files"))
        clawt_daemon_teardown_forget(self, agent_id);
    else if (!record_write(self, agent_id, root, &error))
        g_warning("the removal of %s: %s", agent_id, error->message);
}

void
clawt_daemon_teardown_computer_done(ClawtDaemon *self, const gchar *agent_id,
                                    const GError *error)
{
    g_autofree gchar *path = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /*
     * A 404 is podman's word that there is no such container.
     *
     * NOT_SUPPORTED is nobody's word about the machine: a record is only
     * of a type that has one, and what answers with it is a podomation
     * module that could not be loaded.  Taken for "nothing to destroy" it
     * struck the record off, and the container was left with nothing
     * pointing at it (#1019).
     */
    if (error == NULL || strstr(error->message, "HTTP 404") != NULL) {
        record_strike(self, agent_id, "computer");
        return;
    }

    if (self->state_dir == NULL)
        return;

    path = record_path(self, agent_id);
    if (g_file_test(path, G_FILE_TEST_EXISTS))
        g_warning("agent %s was removed and its machine may still be there: "
                  "%s. The next daemon start tries again; delete %s to leave "
                  "the machine alone", agent_id, error->message, path);
}

void
clawt_daemon_teardown_files_done(ClawtDaemon *self, const gchar *agent_id,
                                 const GError *error)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /*
     * Not waited for to the end, or something could not be removed: the
     * record is what finishes it.  Only what lies outside the roots is
     * not going to be removed the next time either.
     */
    if (error != NULL && !g_error_matches(error, CLAWT_ERROR,
                                          CLAWT_ERROR_INVALID_ARGUMENT))
        return;

    record_strike(self, agent_id, "files");
}

/* ── At the next start ───────────────────────────────────────────── */

/* The machine's name in its backend, whatever agent asks. */
static gchar *
machine_name(ClawtAgentConfig *config)
{
    const gchar *name = NULL;
    gint type = clawt_agent_config_get_enum(config, "computer.type");

    if (type == CLAWT_COMPUTER_CONTAINER)
        name = clawt_agent_config_get_string(config,
                                             "computer.container.name");
    else if (type == CLAWT_COMPUTER_DISTROBOX)
        name = clawt_agent_config_get_string(config,
                                             "computer.distrobox.name");
    else if (type == CLAWT_COMPUTER_VM)
        name = clawt_agent_config_get_string(config, "computer.vm.domain");
    else
        return NULL;

    return name != NULL && *name != '\0'
        ? g_strdup(name)
        : g_strdup_printf("clawt-%s", clawt_agent_config_get_id(config));
}

/* The path with its links followed, or as it is when it is not there. */
static gchar *
real_path(const gchar *path)
{
    g_autofree gchar *expanded = clawt_expand_path(path);
    gchar *resolved = realpath(expanded, NULL);
    gchar *out;

    if (resolved == NULL)
        return g_canonicalize_filename(expanded, NULL);

    out = g_strdup(resolved);
    free(resolved);
    return out;
}

/* The same for a machine declared under `computers:`, in use or not. */
static gchar *
declared_machine_name(ClawtConfig *config, const gchar *computer_id)
{
    const gchar *type = clawt_config_get_computer_string(config, computer_id,
                                                         "type");
    const gchar *name = NULL;
    g_autofree gchar *owner = NULL;

    if (g_strcmp0(type, "container") == 0)
        name = clawt_config_get_computer_string(config, computer_id,
                                                "container.name");
    else if (g_strcmp0(type, "distrobox") == 0)
        name = clawt_config_get_computer_string(config, computer_id,
                                                "distrobox.name");
    else if (g_strcmp0(type, "vm") == 0)
        name = clawt_config_get_computer_string(config, computer_id,
                                                "vm.domain");
    else
        return NULL;

    if (name != NULL && *name != '\0')
        return g_strdup(name);

    owner = clawt_computer_shared_owner(computer_id);
    return g_strdup_printf("clawt-%s", owner);
}

/*
 * Who has what the record names now: an agent whose machine or workspace
 * it is, or a declared machine of that name -- which no agent need be on.
 * A name or a directory may have been given to another since.
 */
static gchar *
taken_over_by(ClawtDaemon *self, ClawtAgentConfig *recorded,
              const gchar *workspace)
{
    GPtrArray *agents = clawt_config_get_agents(self->config);
    g_autofree gchar *machine = recorded != NULL ? machine_name(recorded)
                                                 : NULL;
    g_autofree gchar *dir = workspace != NULL ? real_path(workspace) : NULL;
    guint i;

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(agents, i);
        g_autofree gchar *its_machine = machine_name(agent);
        g_autofree gchar *its_workspace =
            clawt_agent_config_get_workspace(agent);

        if (machine != NULL && g_strcmp0(machine, its_machine) == 0)
            return g_strdup(clawt_agent_config_get_id(agent));

        if (dir != NULL && its_workspace != NULL) {
            g_autofree gchar *its_dir = real_path(its_workspace);

            if (g_str_has_prefix(its_dir, dir) &&
                (its_dir[strlen(dir)] == '\0' ||
                 its_dir[strlen(dir)] == G_DIR_SEPARATOR))
                return g_strdup(clawt_agent_config_get_id(agent));
        }
    }

    if (machine != NULL) {
        g_autoptr(GPtrArray) ids = clawt_config_get_computer_ids(self->config);

        for (i = 0; i < ids->len; i++) {
            const gchar *id = g_ptr_array_index(ids, i);
            g_autofree gchar *declared = declared_machine_name(self->config,
                                                               id);

            if (g_strcmp0(machine, declared) == 0)
                return g_strdup_printf("the shared computer '%s'", id);
        }
    }

    return NULL;
}

/* A configuration of one agent, from the settings the record holds. */
static ClawtConfig *
recorded_config(const gchar *agent_id, YamlMapping *computer,
                ClawtAgentConfig **agent, GError **error)
{
    g_autoptr(ClawtConfig) config = clawt_config_new();
    guint i;

    *agent = clawt_config_add_agent(config, agent_id, error);
    if (*agent == NULL)
        return NULL;

    for (i = 0; i < yaml_mapping_get_size(computer); i++) {
        const gchar *key = yaml_mapping_get_key(computer, i);
        const gchar *value = yaml_mapping_get_string_member(computer, key);
        g_autofree gchar *name = g_strconcat("agents.", key, NULL);
        const ClawtSchemaEntry *entry = clawt_config_schema_lookup(name);
        gint known = 0;

        /* An unknown enum value reads as a default: that is a guess. */
        if (value == NULL || entry == NULL ||
            !g_str_has_prefix(key, "computer.") ||
            (entry->type == CLAWT_SCHEMA_ENUM &&
             !clawt_enum_from_nick(entry->enum_type(), value, &known)) ||
            !clawt_agent_config_set_from_string(*agent, key, value)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_PARSE,
                        "its setting '%s' could not be read", key);
            return NULL;
        }
    }

    if (!yaml_mapping_has_member(computer, "computer.type")) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_PARSE,
                            "it does not say which kind of machine");
        return NULL;
    }

    return g_steal_pointer(&config);
}

static void
on_resumed_files(gboolean ok, gboolean was_linked, const GError *error,
                 gpointer data)
{
    Resume *resume = data;

    (void)was_linked;

    if (ok)
        g_message("agent %s: its files are removed, as its removal asked",
                  resume->agent_id);
    else if (!g_error_matches(error, CLAWT_ERROR,
                              CLAWT_ERROR_INVALID_ARGUMENT))
        g_warning("agent %s was removed and some of its files are not (%s). "
                  "Delete them, or %s/teardowns/%s" RECORD_SUFFIX " to keep "
                  "them", resume->agent_id,
                  error != NULL ? error->message : "?",
                  resume->daemon->state_dir, resume->agent_id);
    else
        /* A path outside the roots stays outside them: said once. */
        g_warning("agent %s was removed and its files are not (%s): "
                  "workspace %s, state %s/agents/%s. They are yours to "
                  "delete", resume->agent_id,
                  error != NULL ? error->message : "?", resume->workspace,
                  resume->daemon->state_dir, resume->agent_id);

    clawt_daemon_teardown_files_done(resume->daemon, resume->agent_id, error);
    g_hash_table_remove(resume->daemon->removing, resume->agent_id);
}

static void
resume_files(Resume *resume)
{
    ClawtAgentPurge *purge;
    g_autoptr(GError) error = NULL;

    if (resume->workspace == NULL) {
        g_hash_table_remove(resume->daemon->removing, resume->agent_id);
        resume_free(resume);
        return;
    }

    purge = clawt_daemon_agent_purge_begin_at(
        resume->daemon, resume->agent_id, resume->workspace, &error);
    if (purge == NULL) {
        on_resumed_files(FALSE, FALSE, error, resume);
        resume_free(resume);
        return;
    }

    clawt_daemon_agent_purge_finish_then(resume->daemon, purge,
                                         on_resumed_files, resume,
                                         resume_free);
}

static void
on_resumed_computer(ClawtDaemon *self, const GError *error, gpointer data)
{
    Resume *resume = data;
    Resume *rest;

    if (error == NULL)
        g_message("agent %s: its machine is removed, as its removal asked",
                  resume->agent_id);
    clawt_daemon_teardown_computer_done(self, resume->agent_id, error);

    /* @data is freed when this returns; the files outlive it. */
    rest = g_new0(Resume, 1);
    rest->daemon = g_object_ref(self);
    rest->agent_id = g_strdup(resume->agent_id);
    rest->workspace = g_steal_pointer(&resume->workspace);
    resume_files(rest);
}

static void
resume_one(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *path = record_path(self, agent_id);
    g_autoptr(YamlNode) root = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent = NULL;
    YamlMapping *machine;
    YamlMapping *files;
    const gchar *workspace = NULL;
    g_autofree gchar *other = NULL;
    Resume *resume;

    /* The save never landed, or the id was used again: it is an agent's. */
    if (clawt_config_get_agent(self->config, agent_id) != NULL) {
        clawt_daemon_teardown_adopted(self, agent_id);
        return;
    }

    root = record_read(self, agent_id, &error);
    if (root == NULL) {
        g_warning("%s: %s; nothing was removed", path, error->message);
        return;
    }
    machine = yaml_mapping_get_mapping_member(yaml_node_get_mapping(root),
                                              "computer");
    files = yaml_mapping_get_mapping_member(yaml_node_get_mapping(root),
                                            "files");

    if (files != NULL) {
        g_autofree gchar *state = agent_state_dir(self, agent_id);

        /* The state root moved: the directory the record means is not
         * the one a removal would take now. */
        workspace = yaml_mapping_get_string_member(files, "workspace");
        if (workspace == NULL ||
            g_strcmp0(yaml_mapping_get_string_member(files, "state_dir"),
                      state) != 0) {
            g_warning("%s: its files are not where this configuration keeps "
                      "an agent's; nothing was removed", path);
            return;
        }
    }

    if (machine != NULL) {
        config = recorded_config(agent_id, machine, &agent, &error);
        if (config != NULL)
            computer = clawt_computer_factory_create(agent, NULL,
                                                     self->pod_bridge,
                                                     &error);
        if (computer == NULL) {
            g_warning("%s: %s; nothing was removed", path, error->message);
            return;
        }
    }

    other = taken_over_by(self, agent, workspace);
    if (other != NULL) {
        g_warning("%s: %s uses what it names now; nothing was removed. "
                  "Delete the record if that is as it should be", path,
                  other);
        return;
    }

    g_message("agent %s was removed and its %s not yet: finishing that now",
              agent_id, machine != NULL && files != NULL ? "machine and files"
                        : machine != NULL ? "machine" : "files");

    if (self->removing == NULL)
        self->removing = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    g_hash_table_add(self->removing, g_strdup(agent_id));

    resume = g_new0(Resume, 1);
    resume->daemon = g_object_ref(self);
    resume->agent_id = g_strdup(agent_id);
    resume->workspace = g_strdup(workspace);

    if (computer == NULL)
        resume_files(resume);
    else
        clawt_daemon_computer_down_then(self, agent_id, computer, TRUE,
                                        on_resumed_computer, resume,
                                        resume_free);
}

void
clawt_daemon_teardowns_resume(ClawtDaemon *self)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GDir) dir = NULL;
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    const gchar *name;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->state_dir == NULL)
        return;

    path = records_dir(self);
    dir = g_dir_open(path, 0, NULL);

    /* Listed first: a record is removed while the directory is walked. */
    while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *id = NULL;

        /* the temporary file of a write cut short */
        if (!g_str_has_suffix(name, RECORD_SUFFIX))
            continue;

        id = g_strndup(name, strlen(name) - strlen(RECORD_SUFFIX));
        if (!clawt_is_valid_id(id)) {
            g_warning("%s/%s is not named for an agent; nothing was removed",
                      path, name);
            continue;
        }
        g_ptr_array_add(ids, g_steal_pointer(&id));
    }

    for (i = 0; i < ids->len; i++)
        resume_one(self, g_ptr_array_index(ids, i));
}
