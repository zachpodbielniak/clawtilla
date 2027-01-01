/*
 * clawt-config.c - clawtilla configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "clawt-store-writer.h"
#include "config/clawt-config.h"
#include "config/clawt-config-private.h"
#include "config/clawt-config-schema.h"
#include "config/clawt-yaml-json.h"
#include "computer/clawt-mount.h"

#include <yaml-glib.h>
#include <string.h>
#include <libreclaw.h>
#include <ai-glib.h>

/* ── Counting edits ──────────────────────────────────────────────── */

/* clawt_config_edits(): atomic, as a configuration is parsed on any thread. */
static guint config_edit_count = 1;

static void
config_edited(void)
{
    g_atomic_int_inc(&config_edit_count);
}

guint
clawt_config_edits(void)
{
    return (guint)g_atomic_int_get(&config_edit_count);
}

/*
 * Every call in this file that changes what a node holds counts itself:
 * the names below are yaml-glib's own, and a macro is not expanded again
 * inside itself.  A count kept at the setters would miss the next setter,
 * and what is remembered against it (clawt_agent_config_follows_links())
 * is a safety answer.  No other file changes a configuration's nodes.
 */
#define yaml_mapping_set_member(...) \
    (config_edited(), yaml_mapping_set_member(__VA_ARGS__))
#define yaml_mapping_remove_member(...) \
    (config_edited(), yaml_mapping_remove_member(__VA_ARGS__))
#define yaml_mapping_set_boolean_member(...) \
    (config_edited(), yaml_mapping_set_boolean_member(__VA_ARGS__))
#define yaml_mapping_set_double_member(...) \
    (config_edited(), yaml_mapping_set_double_member(__VA_ARGS__))
#define yaml_mapping_set_int_member(...) \
    (config_edited(), yaml_mapping_set_int_member(__VA_ARGS__))
#define yaml_mapping_set_mapping_member(...) \
    (config_edited(), yaml_mapping_set_mapping_member(__VA_ARGS__))
#define yaml_mapping_set_null_member(...) \
    (config_edited(), yaml_mapping_set_null_member(__VA_ARGS__))
#define yaml_mapping_set_sequence_member(...) \
    (config_edited(), yaml_mapping_set_sequence_member(__VA_ARGS__))
#define yaml_mapping_set_string_member(...) \
    (config_edited(), yaml_mapping_set_string_member(__VA_ARGS__))
#define yaml_node_set_boolean(...) \
    (config_edited(), yaml_node_set_boolean(__VA_ARGS__))
#define yaml_node_set_double(...) \
    (config_edited(), yaml_node_set_double(__VA_ARGS__))
#define yaml_node_set_int(...) \
    (config_edited(), yaml_node_set_int(__VA_ARGS__))
#define yaml_node_set_mapping(...) \
    (config_edited(), yaml_node_set_mapping(__VA_ARGS__))
#define yaml_node_set_sequence(...) \
    (config_edited(), yaml_node_set_sequence(__VA_ARGS__))
#define yaml_node_set_string(...) \
    (config_edited(), yaml_node_set_string(__VA_ARGS__))
#define yaml_sequence_add_element(...) \
    (config_edited(), yaml_sequence_add_element(__VA_ARGS__))
#define yaml_sequence_remove_element(...) \
    (config_edited(), yaml_sequence_remove_element(__VA_ARGS__))
#define yaml_sequence_add_boolean_element(...) \
    (config_edited(), yaml_sequence_add_boolean_element(__VA_ARGS__))
#define yaml_sequence_add_double_element(...) \
    (config_edited(), yaml_sequence_add_double_element(__VA_ARGS__))
#define yaml_sequence_add_int_element(...) \
    (config_edited(), yaml_sequence_add_int_element(__VA_ARGS__))
#define yaml_sequence_add_mapping_element(...) \
    (config_edited(), yaml_sequence_add_mapping_element(__VA_ARGS__))
#define yaml_sequence_add_null_element(...) \
    (config_edited(), yaml_sequence_add_null_element(__VA_ARGS__))
#define yaml_sequence_add_sequence_element(...) \
    (config_edited(), yaml_sequence_add_sequence_element(__VA_ARGS__))
#define yaml_sequence_add_string_element(...) \
    (config_edited(), yaml_sequence_add_string_element(__VA_ARGS__))

static YamlNode *list_entry(ClawtConfig *config, const gchar *list, const gchar *id);

struct _ClawtConfig {
    GObject      parent_instance;

    gchar       *path;
    YamlNode    *root;        /* always a mapping */
    struct _ConfigLink *link; /* what its agent configurations hold */
    GPtrArray   *agents;      /* ClawtAgentConfig* */
    GPtrArray   *integrations; /* ClawtIntegrationConfig* */
    gboolean     integrations_ready; /* reload_integrations() has built the list */
    GPtrArray   *routines;    /* ClawtRoutine* */
    GPtrArray   *triggers;    /* ClawtTrigger* */
    GPtrArray   *warnings;    /* gchar* */
    YamlNode    *scratch;     /* sequence of scratch agents, never saved */
    YamlNode    *ephemeral;   /* ephemeral agents (0.55.0): the daemon's store, never in the file */
    /*
     * What the file held when it was last read or written (VENTURE #228):
     * a SHA-256 of its bytes, or NULL when there was no file.  A save
     * compares the file with it first and refuses to overwrite a change
     * made by hand since.  The hash rather than the mtime, which a touch
     * moves and a fast edit may not.
     */
    gchar       *file_hash;

    /*
     * Saves off the main loop (VENTURE #243): once the daemon names a
     * context, a save renders the file here and writes it on a thread of
     * the config's own, in order.  `known_hash` is that thread's own idea
     * of what the file holds, so the hand-edit check runs there too.
     */
    GThreadPool  *writer;
    GMainContext *save_context;
    gchar        *known_hash;   /* writer thread only */
    guint         save_delay_ms; /* tests: a slow disk */
    /* GPtrArray of ClawtConfigSave, innermost first: being collected */
    GSList       *captures;
    GPtrArray    *unapplied;    /* ClawtConfigSave *, queued, main thread */

    /*
     * The text of the last save that landed (VENTURE #249), so a reload
     * after it can parse what was written instead of reading the file
     * back on the main loop.  Main thread; NULL until a save lands.
     */
    gchar        *saved_text;

    /* A new text queued to replace the file (VENTURE #252). */
    gboolean      replacing;

    /* Main thread, while the save observer runs: the save's note. */
    const gchar  *saving_note;
};

struct _ClawtConfigSave {
    gint          ref;
    ClawtConfig  *config;    /* owned */
    gchar        *path;
    gchar        *text;
    gchar        *hash;      /* of @text */
    gboolean      done;      /* under save_lock */
    gboolean      applied;   /* main thread: the result taken in */
    GError       *error;
    GPtrArray    *waiters;   /* SaveWaiter *, main thread */

    /*
     * Who made the save (clawt_change_actor_get()), taken when it was
     * asked for: the observer runs when the save lands, after the request
     * that made it has popped its actor, and must still name it.
     */
    gchar        *actor;
    gchar        *via;

    /*
     * A whole new text replacing the file (VENTURE #252): an import or a
     * restore.  Written over a hand edit, as those always were, and
     * kept in the history with @note.
     */
    gboolean      force;
    gchar        *note;
};

typedef struct {
    ClawtConfigSaveFunc func;
    gpointer            data;
} SaveWaiter;

static GMutex save_lock;
static GCond  save_done;

G_DEFINE_FINAL_TYPE(ClawtConfig, clawt_config, G_TYPE_OBJECT)

/*
 * Defined with the rest of the integration code at the end of the file;
 * declared here because loading has to rebuild both lists, and putting
 * the whole of that section above the loader would bury it.
 */
static void reload_integrations(ClawtConfig *self);
static void reload_routines(ClawtConfig *self);
static void reload_triggers(ClawtConfig *self);
static void shadow_agent_exposed_connector_tokens(ClawtConfig *self,
                                                  ClawtAgentConfig *agent);

/*
 * What an agent configuration knows of the configuration that made it.
 *
 * Shared, and cleared when that configuration is finalized.  The agent
 * configuration used to hold the ClawtConfig and its own YAML node
 * unowned, on the claim that the config outlives its agents -- which a
 * reload makes false: the old config was freed while every ClawtAgent
 * still held an agent configuration pointing into it, and a request
 * served from a loop iteration nested in that reload (a removed agent's
 * stop waits by iterating) read the freed tree.  The daemon took SIGSEGV
 * in node_at_path() (VENTURE #435).  A stale agent configuration now
 * reads its own node, which it owns, and the fleet-wide fallbacks read
 * nothing rather than freed memory.
 */
typedef struct _ConfigLink {
    gint         ref_count;
    ClawtConfig *config;      /* NULL once that config is finalized */
} ConfigLink;

static ConfigLink *
config_link_ref(ConfigLink *link)
{
    g_atomic_int_inc(&link->ref_count);
    return link;
}

static void
config_link_unref(ConfigLink *link)
{
    if (link != NULL && g_atomic_int_dec_and_test(&link->ref_count))
        g_free(link);
}

/* The configuration an agent configuration came from, or NULL if gone. */
#define AGENT_OWNER(agent) ((agent)->link != NULL ? (agent)->link->config : NULL)

static ClawtConfig *agent_fleet(ClawtAgentConfig *self);

struct _ClawtAgentConfig {
    gint         ref_count;

    ConfigLink  *link;        /* owned; see ConfigLink */
    gchar       *id;
    YamlNode    *node;        /* the agent's mapping, owned */
    YamlNode    *snapshot;    /* owned; set between begin and commit/rollback */
    gchar       *shadow_reason;
};

/* ── Path walking ────────────────────────────────────────────────── */

/* What somebody wrote around @from, moved to the node that replaces it. */
static void
keep_comments(YamlNode *to, YamlNode *from)
{
    yaml_node_set_leading_comments(to, yaml_node_get_leading_comments(from));
    yaml_node_set_trailing_comment(to, yaml_node_get_trailing_comment(from));
    yaml_node_set_foot_comments(to, yaml_node_get_foot_comments(from),
                                yaml_node_get_foot_blank_before(from));
    yaml_node_set_blank_before(to, yaml_node_get_blank_before(from));
}

/*
 * Finds the node at a dotted path, optionally creating the mappings on the
 * way.  This is the whole of the "access by path" idea: one traversal, used
 * by every getter and setter, instead of a property per option.
 *
 * With @create set, every missing level is made a mapping -- including the
 * last.  That is right because the only caller that creates is looking up a
 * PARENT in order to put a leaf inside it; creating a null there instead
 * would make setting any value under a section the file does not yet have
 * fail, which is most of them on a fresh config.
 */
static YamlNode *
node_at_path(YamlNode    *root,
             const gchar *key,
             gboolean     create)
{
    g_auto(GStrv) parts = NULL;
    YamlNode *current = root;
    guint i;

    if (root == NULL || key == NULL)
        return NULL;

    parts = g_strsplit(key, ".", -1);

    for (i = 0; parts[i] != NULL; i++) {
        YamlMapping *mapping;
        YamlNode *next;

        if (yaml_node_get_node_type(current) != YAML_NODE_MAPPING)
            return NULL;

        mapping = yaml_node_get_mapping(current);
        next = yaml_mapping_get_member(mapping, parts[i]);

        if (next == NULL) {
            if (!create)
                return NULL;

            /*
             * NULL rather than a fresh mapping: yaml_node_new_mapping()
             * takes its argument (transfer none) and refs it, so passing
             * one leaks the caller's ref on every call.  Passing NULL
             * asks it to make its own.
             */
            next = yaml_node_new_mapping(NULL);
            yaml_mapping_set_member(mapping, parts[i], next);
            yaml_node_unref(next);

            next = yaml_mapping_get_member(mapping, parts[i]);
        } else if (create &&
                   yaml_node_get_node_type(next) == YAML_NODE_NULL) {
            /*
             * `runtime:` with nothing under it -- or everything under it
             * commented out -- reads as null, and means an empty section.
             * It is made one, comments kept: refused, every value set
             * under it was dropped and the caller told it was saved.
             */
            YamlNode *section = yaml_node_new_mapping(NULL);

            keep_comments(section, next);
            yaml_mapping_set_member(mapping, parts[i], section);
            yaml_node_unref(section);

            next = yaml_mapping_get_member(mapping, parts[i]);
        }

        current = next;
    }

    return current;
}

/*
 * Re-attaches the schema's documentation to a node.
 *
 * Called when a value is written, so a config the daemon has rewritten
 * still explains itself.  The author's own comments are separate: those
 * were captured on load and live on the same nodes, so both survive.
 */
static void
apply_schema_comment(YamlNode *node, const gchar *schema_key)
{
    g_autoptr(GPtrArray) comment = NULL;

    if (node == NULL)
        return;

    if (yaml_node_get_leading_comments(node) != NULL)
        return;

    comment = clawt_config_schema_comment_for(schema_key);
    if (comment == NULL)
        return;

    yaml_node_set_leading_comments(node, comment);
    yaml_node_set_blank_before(node, TRUE);
}

/* See clawt-config-private.h. */
gboolean
clawt_config_list_add(YamlNode *root, const gchar *section, YamlNode *item, GError **error)
{
    YamlMapping *mapping = yaml_node_get_mapping(root);
    YamlNode *node = yaml_mapping_get_member(mapping, section);

    if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL) {
        /*
         * NULL, not a fresh sequence: yaml_node_new_sequence() refs what
         * it is given, and the caller's reference would leak.
         */
        g_autoptr(YamlNode) fresh = yaml_node_new_sequence(NULL);

        if (node != NULL) {
            /*
             * What is commented out under the section goes above its first
             * item, where it stood: yaml-glib writes comments at the foot
             * of a mapping, and of a list drops them.
             */
            if (yaml_node_get_foot_comments(node) != NULL) {
                yaml_node_set_leading_comments(item, yaml_node_get_foot_comments(node));
                yaml_node_set_blank_before(item, yaml_node_get_foot_blank_before(node));
            }
            keep_comments(fresh, node);
            yaml_node_set_foot_comments(fresh, NULL, FALSE);
        }
        yaml_mapping_set_member(mapping, section, fresh);
        node = yaml_mapping_get_member(mapping, section);
        apply_schema_comment(node, section);
    }

    if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "%s: in the configuration is not a list, so nothing can "
                    "be added to it; make each entry under it start with "
                    "'- '", section);
        return FALSE;
    }

    yaml_sequence_add_element(yaml_node_get_sequence(node), item);
    return TRUE;
}

/* ── Reading, with schema defaults ───────────────────────────────── */

static const gchar *
schema_default_for(const gchar *key)
{
    const ClawtSchemaEntry *entry = clawt_config_schema_lookup(key);

    return (entry != NULL) ? entry->default_value : NULL;
}

/*
 * A scalar's text, or NULL when there is none -- absent, null, or empty.
 *
 * Empty is absent.  Until yaml-glib 6d20852 a quoted "" parsed as null,
 * so `model: ""` in clawtilla.yaml -- the spelling the generated config
 * uses for every string left at an empty default -- has always meant
 * "not set": an agent's empty model fell back to defaults.model and an
 * empty ack_check_model to the schema's.  yaml-glib now reads it as the
 * empty string YAML 1.2 says it is, and without this every such key
 * would stop its fallback and hand "" on, down to an agent rendered with
 * `model: ""`.  It also makes a value cleared to "" over IPC mean the
 * same before a restart as after one, which it did not.
 */
static const gchar *
scalar_string(YamlNode *node)
{
    const gchar *text;

    if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
        return NULL;

    text = yaml_node_get_string(node);

    return (text != NULL && text[0] != '\0') ? text : NULL;
}

/*
 * Reads a mapping member as a string, tolerating absence.
 *
 * yaml_node_get_string() asserts on NULL, and yaml_mapping_get_member()
 * returns NULL for any key the author did not write -- which for optional
 * settings is most of them.  Wrapping the pair once means every optional
 * read is not its own chance to crash on a config that merely left
 * something out.
 */
static const gchar *
member_string(YamlMapping *mapping, const gchar *key)
{
    YamlNode *node;

    if (mapping == NULL || key == NULL)
        return NULL;

    node = yaml_mapping_get_member(mapping, key);

    return scalar_string(node);
}

static const gchar *
lookup_string(YamlNode *root, const gchar *key)
{
    return scalar_string(node_at_path(root, key, FALSE));
}

/*
 * Every flag in the file is read by the words clawt_boolean_from_text()
 * knows, in any case, and by no other list: `1` was true for an agent and
 * false for a routine, and a value the setters accept has to be the value
 * the getters read.
 */
static gboolean
string_to_boolean(const gchar *value, gboolean fallback)
{
    gboolean parsed = FALSE;

    if (value == NULL)
        return fallback;

    return clawt_boolean_from_text(value, &parsed) && parsed;
}

/* A flag's scalar, read as string_to_boolean() reads it. */
static gboolean
node_to_boolean(YamlNode *node)
{
    return string_to_boolean(scalar_string(node), FALSE);
}

/* ── Agent configuration ─────────────────────────────────────────── */

static ClawtAgentConfig *
clawt_agent_config_new(ClawtConfig *config,
                       const gchar *id,
                       YamlNode    *node)
{
    ClawtAgentConfig *self = g_new0(ClawtAgentConfig, 1);

    self->ref_count = 1;
    self->link = config_link_ref(config->link);
    self->id = g_strdup(id);
    self->node = yaml_node_ref(node);

    return self;
}

ClawtAgentConfig *
clawt_agent_config_ref(ClawtAgentConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);
    return self;
}

void
clawt_agent_config_unref(ClawtAgentConfig *self)
{
    if (self == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;

    g_clear_pointer(&self->snapshot, yaml_node_unref);
    g_clear_pointer(&self->node, yaml_node_unref);
    g_clear_pointer(&self->link, config_link_unref);
    g_free(self->id);
    g_free(self->shadow_reason);
    g_free(self);
}

G_DEFINE_BOXED_TYPE(ClawtAgentConfig, clawt_agent_config,
                    clawt_agent_config_ref, clawt_agent_config_unref)

static void
agent_mark_shadow(ClawtAgentConfig *self, const gchar *format, ...)
{
    va_list args;

    /* The first reason is the useful one; later ones are usually knock-ons. */
    if (self->shadow_reason != NULL)
        return;

    va_start(args, format);
    self->shadow_reason = g_strdup_vprintf(format, args);
    va_end(args);
}

static YamlNode *computer_entry(ClawtConfig *config, const gchar *id);

/* A socket check re-reads mounts. That parse must not repeat the scope warning. */
void clawt_config_mount_warnings_push(void);
void clawt_config_mount_warnings_pop(void);

/*
 * Validates one agent, turning anything unusable into a shadow rather than
 * an error.
 *
 * This is the forward-compatibility rule: a config written by a newer
 * clawtilla naming a computer type this build has never heard of should
 * disable that one agent, not stop the daemon starting the other nine.
 */
static void
agent_validate(ClawtAgentConfig *self)
{
    const gchar *computer_type;
    const gchar *confine;
    gint value = 0;

    if (!clawt_is_valid_id(self->id)) {
        agent_mark_shadow(self,
                          "agent id '%s' is not usable: ids may hold only "
                          "lowercase letters, digits, '-' and '_', and must "
                          "not start with punctuation",
                          self->id != NULL ? self->id : "");
        return;
    }

    /*
     * A well-formed id can still be a name the routing keys on.  An
     * agent called "clawtilla" would sign its messages as the system --
     * every one passing the loop guard unmeasured and closing the
     * exchange it lands in -- and one called "user" would read as the
     * operator.  Shadowed, not fatal: the other nine agents still start.
     */
    if (clawt_agent_id_is_reserved(self->id)) {
        agent_mark_shadow(self,
                          "agent id '%s' is reserved: it is a sender name "
                          "clawtilla's own routing keys on. Pick another.",
                          self->id);
        return;
    }

    /*
     * The two persona forms are documented as alternatives and were never
     * checked, so both were rendered: an agent got its identity files AND
     * an inline prompt, with nothing saying only one was meant to apply.
     */
    if (clawt_agent_config_get_string(self, "persona.system_prompt") != NULL) {
        g_auto(GStrv) identity =
            clawt_agent_config_get_string_list(self, "persona.identity_files");

        if (identity != NULL && identity[0] != NULL) {
            agent_mark_shadow(self,
                              "persona.system_prompt and "
                              "persona.identity_files are alternatives; "
                              "set one or the other");
            return;
        }
    }

    {
        const gchar *timeout = clawt_agent_config_get_string(
            self, "runtime.process_timeout_ms");
        guint64 parsed;

        /* An out-of-range deadline must not become libreclaw's disabled
         * default after the agent has been reported as configured. */
        if (timeout == NULL || !g_ascii_string_to_unsigned(
                timeout, 10, 0, G_MAXINT, &parsed, NULL)) {
            agent_mark_shadow(self,
                              "runtime.process_timeout_ms must be an integer "
                              "between 0 and %d (0 disables)", G_MAXINT);
            return;
        }
    }

    {
        const gchar *wait = clawt_agent_config_get_string(
            self, "runtime.background_wait_ms");
        guint64 parsed;

        /* The same rule: a bad bound must not render as some other one. */
        if (wait == NULL || !g_ascii_string_to_unsigned(
                wait, 10, 0, G_MAXINT, &parsed, NULL)) {
            agent_mark_shadow(self,
                              "runtime.background_wait_ms must be an integer "
                              "between 0 and %d (0 waits as long as the CLI "
                              "runs)", G_MAXINT);
            return;
        }
    }

    computer_type = clawt_agent_config_get_string(self, "computer.type");
    if (computer_type != NULL &&
        !clawt_enum_from_nick(CLAWT_TYPE_COMPUTER_TYPE, computer_type,
                              &value)) {
        /*
         * The list comes from the enum rather than from a sentence here.
         * It used to be written out, and had read "none, host, container
         * and vm" ever since distrobox was added -- so the one message
         * whose whole job is to say what may be written left out a type
         * this build supports, and did it with complete confidence.
         */
        g_autofree gchar *known =
            clawt_enum_nick_list(CLAWT_TYPE_COMPUTER_TYPE);

        agent_mark_shadow(self,
                          "unknown computer type '%s'; this build knows %s",
                          computer_type, known);
        return;
    }

    confine = clawt_agent_config_get_string(self, "computer.host.confine");
    if (confine != NULL &&
        !clawt_enum_from_nick(CLAWT_TYPE_CONFINE_MODE, confine, &value)) {
        g_autofree gchar *known =
            clawt_enum_nick_list(CLAWT_TYPE_CONFINE_MODE);

        agent_mark_shadow(self,
                          "unknown confinement mode '%s'; this build knows "
                          "%s", confine, known);
        return;
    }

    /*
     * prompt.tools_listing is read when TOOLS.org is regenerated. A
     * word this build does not know must not come out as full: that
     * is the larger listing, and the operator wrote the other one.
     */
    {
        const gchar *listing =
            clawt_agent_config_get_string(self, "prompt.tools_listing");

        if (listing != NULL &&
            !clawt_enum_from_nick(CLAWT_TYPE_TOOLS_LISTING, listing,
                                  &value)) {
            g_autofree gchar *known =
                clawt_enum_nick_list(CLAWT_TYPE_TOOLS_LISTING);

            agent_mark_shadow(self,
                              "unknown prompt.tools_listing '%s'; this "
                              "build knows %s", listing, known);
            return;
        }
    }

    /*
     * The container's SELinux level.  A value that is not auto, random or
     * an MCS level is a shadow with the reason, never a container made at
     * podman's random pair instead: the operator chose a level so that a
     * shared folder would work, and quietly not honouring it is the
     * failure the key exists to prevent.  "disable" is refused by name.
     */
    {
        g_autoptr(GError) why = NULL;

        if (!clawt_selinux_level_parse(
                clawt_agent_config_get_string(self, CLAWT_SELINUX_LEVEL_KEY),
                NULL, &why)) {
            agent_mark_shadow(self, "%s", why->message);
            return;
        }
    }

    /*
     * Whether podman's init runs as PID 1.  A boolean is read as false
     * for any word but true, so a typo here would quietly turn the init
     * off -- and the next start would recreate a kept container to match,
     * losing what was installed in it for a spelling mistake.  So a value
     * that is not a boolean is a shadow with the reason, as the SELinux
     * level's is.
     */
    {
        const gchar *init =
            clawt_agent_config_get_string(self, CLAWT_CONTAINER_INIT_KEY);

        if (init != NULL && !clawt_boolean_from_text(init, NULL)) {
            agent_mark_shadow(self,
                              "%s: '%s' is not true or false",
                              CLAWT_CONTAINER_INIT_KEY, init);
            return;
        }
    }

    /*
     * The agent's own confinement, decided here so every surface that
     * shows a shadow shows why.  Both refusals are the never-downgrade
     * rule: an agent somebody asked to have confined that would run
     * unconfined instead is the worst of the available outcomes, so it
     * does not run at all and says what to change.
     */
    {
        const gchar *wanted =
            clawt_agent_config_get_string(self, "runtime.confine");

        if (wanted != NULL &&
            !clawt_enum_from_nick(CLAWT_TYPE_RUNTIME_CONFINE, wanted,
                                  &value)) {
            g_autofree gchar *known =
                clawt_enum_nick_list(CLAWT_TYPE_RUNTIME_CONFINE);

            agent_mark_shadow(self,
                              "unknown runtime.confine '%s'; this build "
                              "knows %s", wanted, known);
            return;
        }

        if (clawt_agent_config_get_enum(self, "runtime.confine") ==
                CLAWT_RUNTIME_CONFINE_BWRAP) {
            g_autoptr(GError) why = NULL;

            if (!clawt_agent_confine_check(self, &why)) {
                agent_mark_shadow(self, "%s", why->message);
                return;
            }
        }
    }

    /*
     * The network, which only the sandbox can enforce: a process outside
     * a network namespace of its own can ignore HTTPS_PROXY, so gated or
     * none without bwrap would be a setting that described a wall and
     * built none.  A shadow with the reason, never an open network.
     */
    {
        const gchar *wanted =
            clawt_agent_config_get_string(self, "runtime.network");

        if (wanted != NULL &&
            !clawt_enum_from_nick(CLAWT_TYPE_RUNTIME_NETWORK, wanted,
                                  &value)) {
            g_autofree gchar *known =
                clawt_enum_nick_list(CLAWT_TYPE_RUNTIME_NETWORK);

            agent_mark_shadow(self,
                              "unknown runtime.network '%s'; this build "
                              "knows %s", wanted, known);
            return;
        }

        if (clawt_agent_config_get_enum(self, "runtime.network") !=
                CLAWT_RUNTIME_NETWORK_OPEN &&
            !clawt_agent_confine_wanted(self)) {
            agent_mark_shadow(self,
                              "runtime.network: %s needs runtime.confine: "
                              "bwrap -- outside the sandbox the agent's CLI "
                              "could ignore the gate. Turn sandboxing on, "
                              "or set runtime.network: open. The agent is "
                              "not run on an open network instead",
                              wanted != NULL ? wanted : "gated");
            return;
        }
    }

    /*
     * A host computer without the confirmation is a shadow rather than a
     * silently-confined agent.  Quietly falling back to a safer mode would
     * be the wrong kind of helpful: the user asked for something the daemon
     * will not do, and should be told so.
     */
    /*
     * A display computer's commands run on the same real machine
     * (0.51.0), so it takes the same two acts as host.
     */
    if ((g_strcmp0(computer_type, "host") == 0 ||
         g_strcmp0(computer_type, "display") == 0) &&
        !clawt_agent_config_get_boolean(self,
                                        "computer.host.confirm_host_control")) {
        agent_mark_shadow(self,
                          "a %s computer needs "
                          "computer.host.confirm_host_control: true -- it "
                          "gives the agent your real machine",
                          computer_type);
        return;
    }

    /*
     * And the fleet's half of the same decision.  The schema has said
     * since daemon.allow_unconfined_host was written that `confine: none`
     * "requires this AND confirm_host_control on the agent itself", and
     * only the agent's half was ever checked -- so the key existed, was
     * documented, defaulted to false, and gated nothing.  One line in one
     * agent block handed over the whole machine, which is precisely the
     * single typo the two-act rule exists to stop.
     */
    if ((g_strcmp0(computer_type, "host") == 0 ||
         g_strcmp0(computer_type, "display") == 0) &&
        clawt_agent_config_get_enum(self, "computer.host.confine") ==
            CLAWT_CONFINE_NONE &&
        (AGENT_OWNER(self) == NULL ||
         !clawt_config_get_boolean(AGENT_OWNER(self),
                                   "daemon.allow_unconfined_host"))) {
        agent_mark_shadow(self,
                          "computer.host.confine: none needs "
                          "daemon.allow_unconfined_host: true as well -- "
                          "running unconfined on your real machine takes "
                          "two deliberate acts, not one. Set it, or pick a "
                          "confinement mode");
        return;
    }

    /*
     * A browser has to be one this build can start, and a shared one has
     * to exist.  An agent told it has browser tools and given none spends
     * its turns finding that out, so it is disabled with the reason.
     */
    {
        gint mode = clawt_agent_config_get_enum(self, "browser.mode");
        const gchar *use = lookup_string(self->node, "browser.use");

        if (mode != CLAWT_BROWSER_NONE && !clawt_browser_build_available()) {
            agent_mark_shadow(self, "browser.mode: %s needs clawtilla built with "
                              "GSURF=1, and this one was not -- rebuild with "
                              "`make GSURF=1`, or set browser.mode: none",
                              mode == CLAWT_BROWSER_OWN ? "own" : "shared");
            return;
        }
        if (mode == CLAWT_BROWSER_SHARED &&
            (use == NULL || *use == '\0' || list_entry(AGENT_OWNER(self), "browsers", use) == NULL ||
             !clawt_is_valid_id(use))) {
            agent_mark_shadow(self, "browser.use: there is no browser '%s' under "
                              "browsers:", use != NULL ? use : "");
            return;
        }
    }

    /*
     * A shared machine has to exist, and has to be one several agents can
     * be on. A host computer is the real machine confined to one agent's
     * workspace; "sharing" one would be each agent's confinement quietly
     * becoming the first agent's.
     */
    {
        const gchar *use = lookup_string(self->node, "computer.use");

        if (use != NULL && *use != '\0') {
            gint type = 0;

            if (computer_entry(AGENT_OWNER(self), use) == NULL || !clawt_is_valid_id(use)) {
                agent_mark_shadow(self, "computer.use: there is no computer '%s' under "
                                  "computers:", use);
                return;
            }

            type = clawt_agent_config_get_enum(self, "computer.type");
            if (type == CLAWT_COMPUTER_HOST || type == CLAWT_COMPUTER_DISPLAY) {
                agent_mark_shadow(self, "computer.use: '%s' is a host or display computer, which is "
                                  "one agent confined to its own workspace and cannot be "
                                  "shared; make it a container, distrobox, VM or ssh "
                                  "machine", use);
                return;
            }
        }
    }

    /*
     * A socket that answers as this agent goes only where this agent is
     * alone, and only where a socket can go: a VM's share carries none, a
     * host command has the agent's own, and on a shared machine everybody
     * else would read as this agent (VENTURE #1042).
     */
    if (clawt_agent_config_get_enum(self, "computer.agent_socket") ==
        CLAWT_COMPUTER_SOCKET_READ) {
        const gchar *use = lookup_string(self->node, "computer.use");
        gint type = clawt_agent_config_get_enum(self, "computer.type");

        if (use != NULL && *use != '\0') {
            agent_mark_shadow(self, "computer.agent_socket: read answers as "
                              "this agent, and '%s' is a machine other agents "
                              "use too; give the agent a container of its "
                              "own, or set it to none", use);
            return;
        }

        if (type != CLAWT_COMPUTER_CONTAINER) {
            agent_mark_shadow(self, "computer.agent_socket: read needs "
                              "computer.type: container, and this agent's is "
                              "%s; set it to none",
                              clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_TYPE,
                                                 type));
            return;
        }
    }

    /*
     * Confined tools fail closed (VENTURE #431).  An agent that asked for
     * its CLI's own tools to be taken away and cannot have that -- its
     * provider or a fallback cannot be confined, or its computer is none
     * or a distrobox -- is a shadow with the reason, never an agent
     * started with the tools its configuration says it does not have.
     */
    if (clawt_agent_confine_tools_wanted(self)) {
        g_autofree gchar *why = clawt_agent_confine_tools_refusal(self);

        if (why != NULL) {
            gboolean own = clawt_agent_config_has_key(self,
                                                      "computer.confine_tools");

            agent_mark_shadow(self, "%s%s. The agent is not run with its "
                              "own tools instead", why,
                              own ? "" : " (from defaults.confine_tools)");
            return;
        }
    }

    /*
     * A rule that does not parse is a shadow, not a skipped line: an
     * agent whose `exec=ask` was misspelt would otherwise run every
     * command unasked while its config says it asks.
     */
    {
        g_auto(GStrv) rules = clawt_agent_config_get_string_list(self, "policy.rules");
        g_autoptr(GError) rule_error = NULL;

        if (!clawt_policy_validate_rules((const gchar * const *)rules, &rule_error)) {
            agent_mark_shadow(self, "policy.rules: %s", rule_error->message);
            return;
        }
    }

    /*
     * An account the agent cannot use is a shadow, not a warning: running
     * the turn on the default login instead spends somebody else's
     * subscription and reports nothing.
     */
    {
        const gchar *account_id = clawt_agent_config_get_string(self, "model.account");

        if (account_id != NULL && *account_id != '\0' && AGENT_OWNER(self) != NULL) {
            g_autoptr(ClawtAccountSpec) account =
                clawt_config_get_account(AGENT_OWNER(self), account_id);
            g_autoptr(GError) account_error = NULL;

            if (account == NULL) {
                agent_mark_shadow(self, "model.account: no account '%s' in accounts:",
                                  account_id);
                return;
            }
            if (!clawt_account_check(account,
                                     clawt_agent_config_get_string(self, "model.provider"),
                                     &account_error)) {
                agent_mark_shadow(self, "model.account: %s", account_error->message);
                return;
            }

            /*
             * The login directory is bound writable into the box.
             * The same refusal as a mount: name the key and do not
             * start the agent (VENTURE #92). grant() refuses the box
             * as well; this is what stops it being started.
             */
            if (account->config_dir != NULL) {
                g_autoptr(GError) why = NULL;
                g_autofree gchar *key = NULL;

                if (clawt_mount_exposes_sockets(account->config_dir,
                                                AGENT_OWNER(self), &why)) {
                    key = g_strdup_printf("accounts.%s.config_dir",
                                          account->id != NULL ? account->id
                                                              : "");
                    agent_mark_shadow(self, "%s: %s", key, why->message);
                    return;
                }
            }
        }
    }

    /*
     * A connector token_file is bound read-only into this agent's box.
     * The same refusal as config_dir above (VENTURE #92). The instance
     * list does not exist until reload_integrations(), and that pass
     * still shadows so the first load works. revalidate() only reaches
     * here, so once the list exists this is what keeps the shadow.
     * Not clawt_integration_resolve_for_agent(): that reads every
     * instance's scope, and a misspelt scope warns at the read. The
     * warning belongs to the caller who asked.
     */
    if (AGENT_OWNER(self) != NULL && AGENT_OWNER(self)->integrations_ready) {
        shadow_agent_exposed_connector_tokens(AGENT_OWNER(self), self);

        if (clawt_agent_config_is_shadow(self))
            return;
    }

    /*
     * The fallbacks, for the same reason as the account above and one
     * more: an entry that is another sign-in to the agent's own
     * subscription would be dropped by libreclaw with a line in a log
     * nobody reads, and the agent would run with fewer backups than its
     * config says -- or, had libreclaw not refused it, rotate accounts
     * past a usage limit, which breaks the provider's terms.  Neither is
     * a thing to discover at the limit.
     */
    if (AGENT_OWNER(self) != NULL) {
        g_autoptr(GPtrArray) fallbacks = clawt_agent_config_get_fallbacks(self);
        g_autoptr(GError) fallback_error = NULL;
        YamlNode *list = node_at_path(self->node, "model.fallbacks", FALSE);

        /* Half an entry is refused here, not dropped by the getter. */
        if (list != NULL &&
            yaml_node_get_node_type(list) == YAML_NODE_SEQUENCE &&
            yaml_sequence_get_length(yaml_node_get_sequence(list)) !=
                fallbacks->len) {
            agent_mark_shadow(self, "model.fallbacks: every entry needs a "
                              "provider and a model");
            return;
        }

        if (!clawt_config_check_fallbacks(
                AGENT_OWNER(self),
                clawt_agent_config_get_string(self, "model.provider"),
                clawt_agent_config_get_string(self, "model.account"),
                fallbacks, &fallback_error)) {
            agent_mark_shadow(self, "model.fallbacks: %s",
                              fallback_error->message);
            return;
        }
    }

    {
        g_autofree gchar *mount_error = NULL;
        g_autoptr(GPtrArray) mounts = clawt_agent_config_get_mounts(self);
        ClawtConfig *fleet = clawt_agent_config_get_config(self);
        const gchar *id = clawt_agent_config_get_id(self);
        guint i;

        /*
         * Before the shape check, so the shadow names the key.  An own
         * mount reaches the bwrap box on every computer type.  A default
         * reaches container, distrobox and VM computers only, and only
         * while computer.default_mounts is on.
         */
        for (i = 0; mounts != NULL && i < mounts->len; i++) {
            ClawtMount *mount = g_ptr_array_index(mounts, i);
            g_autoptr(GError) why = NULL;
            g_autofree gchar *key = NULL;

            if (clawt_mount_get_mount_type(mount) == CLAWT_MOUNT_VOLUME ||
                clawt_mount_get_mount_type(mount) == CLAWT_MOUNT_TMPFS)
                continue;

            if (!clawt_mount_exposes_sockets(clawt_mount_get_source(mount),
                                             fleet, &why))
                continue;

            key = g_strdup_printf("agents.%s.computer.mounts[%u]",
                                  id != NULL ? id : "", i);
            agent_mark_shadow(self, "%s: %s", key, why->message);
            return;
        }

        if (fleet != NULL &&
            clawt_computer_type_takes_mounts(
                (ClawtComputerType)clawt_agent_config_get_enum(
                    self, "computer.type")) &&
            clawt_agent_config_get_boolean(self, "computer.default_mounts")) {
            g_autoptr(GPtrArray) defaults = NULL;
            const gchar *team = clawt_agent_config_get_string(self, "team");

            /*
             * The scope warning belongs to the caller's own read of
             * this list. This one only asks about sockets.
             */
            clawt_config_mount_warnings_push();
            defaults = clawt_config_get_default_mounts(fleet);
            clawt_config_mount_warnings_pop();

            for (i = 0; defaults != NULL && i < defaults->len; i++) {
                ClawtMount *mount = g_ptr_array_index(defaults, i);
                g_autoptr(GError) why = NULL;
                g_autofree gchar *key = NULL;

                if (clawt_mount_get_mount_type(mount) == CLAWT_MOUNT_VOLUME ||
                    clawt_mount_get_mount_type(mount) == CLAWT_MOUNT_TMPFS)
                    continue;

                if (!clawt_mount_covers(mount, id, team))
                    continue;

                if (!clawt_mount_exposes_sockets(
                        clawt_mount_get_source(mount), fleet, &why))
                    continue;

                key = g_strdup_printf("defaults.mounts[%u]", i);
                agent_mark_shadow(self, "%s: %s", key, why->message);
                return;
            }
        }

        {
            g_auto(GStrv) extra = clawt_agent_config_get_string_list(
                self, "runtime.confine_paths");

            for (i = 0; extra != NULL && extra[i] != NULL; i++) {
                g_autoptr(GError) why = NULL;
                g_autofree gchar *key = NULL;

                if (!clawt_mount_exposes_sockets(extra[i], fleet, &why))
                    continue;

                key = g_strdup_printf("agents.%s.runtime.confine_paths[%u]",
                                      id != NULL ? id : "", i);
                agent_mark_shadow(self, "%s: %s", key, why->message);
                return;
            }
        }

        for (i = 0; mounts != NULL && i < mounts->len; i++) {
            g_autoptr(GError) error = NULL;

            if (!clawt_mount_validate(g_ptr_array_index(mounts, i), &error)) {
                agent_mark_shadow(self, "mount %u: %s", i, error->message);
                return;
            }
        }

        /*
         * Overlapping targets are checked across the set rather than per
         * mount: two mounts at /work and /work/src would each validate alone
         * and then have one silently hide the other.
         */
        for (i = 0; mounts != NULL && i < mounts->len; i++) {
            const gchar *a = clawt_mount_get_target(
                g_ptr_array_index(mounts, i));
            guint j;

            for (j = i + 1; j < mounts->len; j++) {
                const gchar *b = clawt_mount_get_target(
                    g_ptr_array_index(mounts, j));

                if (g_strcmp0(a, b) == 0) {
                    agent_mark_shadow(self,
                                      "two mounts share the target '%s'", a);
                    return;
                }
            }
        }
    }
}

const gchar *
clawt_agent_config_get_id(ClawtAgentConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->id;
}

gboolean
clawt_agent_config_revalidate(ClawtAgentConfig *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    /*
     * Cleared first, because agent_mark_shadow() keeps the *first* reason
     * and ignores later ones -- so revalidating without this would leave
     * the old refusal in place however the config had changed.
     */
    g_clear_pointer(&self->shadow_reason, g_free);
    agent_validate(self);

    return self->shadow_reason == NULL;
}

gboolean
clawt_agent_config_is_shadow(ClawtAgentConfig *self)
{
    g_return_val_if_fail(self != NULL, TRUE);
    return self->shadow_reason != NULL;
}

const gchar *
clawt_agent_config_get_shadow_reason(ClawtAgentConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->shadow_reason;
}

/*
 * Reads an agent value with a two-step fallback: the agent's own block, then
 * the matching defaults.* key, then the schema default.
 *
 * The defaults step is what makes the `defaults:` section mean anything --
 * an agent that says nothing about its model should follow the fleet's
 * choice rather than the schema's.
 */

/*
 * The schema entry describing an agent-relative key.
 *
 * Most are `agents.<key>`. The ones that can also be set fleet-wide are
 * not: `mailbox.overflow` inside an agent is the schema's
 * `orchestration.mailbox.overflow`, and there is no `agents.mailbox.*`
 * row at all.
 *
 * Looking only under `agents.` therefore found nothing for those, and
 * each getter did something different and wrong with that -- get_enum
 * returned 0, which for the overflow policy is `reject`, whatever the
 * fleet had chosen. One resolver now, used by all of them.
 */
static const ClawtSchemaEntry *
agent_schema_entry(const gchar *key)
{
    g_autofree gchar *schema_key = NULL;
    const ClawtSchemaEntry *entry;
    const gchar *fleet_key;

    if (key == NULL)
        return NULL;

    schema_key = g_strdup_printf("agents.%s", key);
    entry = clawt_config_schema_lookup(schema_key);

    if (entry != NULL)
        return entry;

    fleet_key = clawt_config_schema_fleet_key_for(key);

    return (fleet_key != NULL) ? clawt_config_schema_lookup(fleet_key) : NULL;
}

/*
 * The schema default for an agent-relative key, through the same
 * resolver.
 */
static const gchar *
agent_schema_default(const gchar *key)
{
    const ClawtSchemaEntry *entry = agent_schema_entry(key);

    return (entry != NULL) ? entry->default_value : NULL;
}

/*
 * The one key whose default depends on who the agent is.
 *
 * An orchestrator's job is carrying one operator's intent across
 * conversations, and the partitioned default is the wrong shape for
 * that job: the chief of staff this surfaced on was three context
 * windows that had never met, and a team lead is the same role one
 * level down.  So marking an agent chief_of_staff -- on the agent or
 * through orchestration.chief_of_staff -- or giving it team_role:
 * lead, flips this key's *default* to agent mode.  A default rather
 * than a write, deliberately: an explicit session.routing_mode always
 * wins, dropping the role restores the ordinary default, and nothing
 * mutates a second key behind the operator's back when a role is
 * toggled.
 *
 * The nick comes off libreclaw's own enum rather than a literal here,
 * because a literal that drifted from the enum would render a value
 * libreclaw warns about and silently reverts -- to precisely the
 * partitioning the role was supposed to leave.  The relationship
 * between the keys is stated in the schema's doc for
 * agents.session.routing_mode; this is the code for it, in the one
 * resolver every reader of the key goes through.
 */
/*
 * Whether @agent_id is in a room with more than two members.
 *
 * Which decides how many sessions the agent may be partitioned into,
 * and that is a correctness question rather than a preference.  A group
 * room is the first room where more than one *other* party speaks, so
 * under `sender-room` an agent has a session per counterparty in the
 * same room -- and every piece of clawtilla's per-room turn state is
 * keyed on the room alone, because until now a room implied one
 * session.  The typing indicator carries the room and not the session,
 * so the daemon cannot even tell those turns apart.
 */
gboolean
clawt_config_agent_is_in_a_group_room(ClawtConfig *config,
                                      const gchar *agent_id)
{
    g_autoptr(GPtrArray) rooms = NULL;
    guint i;

    if (config == NULL || agent_id == NULL)
        return FALSE;

    rooms = clawt_config_get_rooms(config);

    for (i = 0; rooms != NULL && i < rooms->len; i++) {
        ClawtRoomSpec *spec = g_ptr_array_index(rooms, i);
        gsize members = 0;
        gboolean here = FALSE;
        gsize j;

        for (j = 0; spec->members != NULL && spec->members[j] != NULL; j++) {
            members++;

            if (g_strcmp0(spec->members[j], agent_id) == 0)
                here = TRUE;
        }

        if (here && members > 2)
            return TRUE;
    }

    return FALSE;
}

/*
 * Whether @self coordinates other agents: the chief of staff, by either
 * spelling, or a team's lead.  Its one session takes every wake of the
 * work it hands out, so several defaults are different for it.
 */
static gboolean
agent_coordinates(ClawtAgentConfig *self)
{
    const gchar *named;

    if (clawt_agent_config_get_boolean(self, "chief_of_staff") ||
        (ClawtTeamRole)clawt_agent_config_get_enum(self, "team_role") ==
            CLAWT_TEAM_LEAD)
        return TRUE;

    /* The fleet-level spelling of the same role. */
    if (AGENT_OWNER(self) == NULL)
        return FALSE;

    named = clawt_config_get_string(AGENT_OWNER(self),
                                    "orchestration.chief_of_staff");

    return named != NULL &&
           g_strcmp0(named, lookup_string(self->node, "id")) == 0;
}

/*
 * The defaults that bound a coordinating agent's context, when nobody
 * set them: notices in a ten-minute digest, and -- when it runs one
 * conversation (routing_mode agent) -- a fresh session for each new
 * task and one at least once a day (VENTURE #225: a lead woken only by
 * settles, waits and routines never gets a new task, and grew one
 * context for three days).  Everybody else gets the schema's, which is
 * off for all three.
 */
static const gchar *
context_role_default(ClawtAgentConfig *self, const gchar *key)
{
    if (g_strcmp0(key, "mailbox.digest_seconds") != 0 &&
        g_strcmp0(key, "session.fresh_on_task") != 0 &&
        g_strcmp0(key, "session.max_age_minutes") != 0)
        return NULL;

    if (!agent_coordinates(self))
        return NULL;

    if (g_strcmp0(key, "mailbox.digest_seconds") == 0)
        return "600";

    /*
     * A fresh session clears every session the agent has.  With
     * routing_mode agent that is its one conversation; in room or
     * sender-room mode it would be every room's, so the role does not
     * ask for it there -- only an explicit value does.
     */
    if (g_strcmp0(clawt_agent_config_get_string(self, "session.routing_mode"),
                  "agent") != 0)
        return NULL;

    if (g_strcmp0(key, "session.max_age_minutes") == 0)
        return "1440";

    return "true";
}

static const gchar *
routing_mode_role_default(ClawtAgentConfig *self)
{
    GEnumClass *cls;
    const gchar *nick;
    gboolean orchestrator;

    orchestrator = agent_coordinates(self);

    /*
     * A group room takes the middle answer.
     *
     * `room` mode is one session per room, which is what every piece of
     * per-room turn state here already assumes -- and it leaves direct
     * conversations partitioned, since clawtilla always supplies a room
     * and `dm:<a>:<b>` is unique per pair.  An orchestrator still wants
     * `agent`, which subsumes it, so the stronger answer wins.
     */
    if (!orchestrator &&
        !clawt_config_agent_is_in_a_group_room(AGENT_OWNER(self),
                                               lookup_string(self->node,
                                                             "id")))
        return NULL;

    cls = g_type_class_ref(LC_TYPE_ROUTING_MODE);
    nick = g_enum_get_value(cls,
                            orchestrator ? LC_ROUTING_MODE_AGENT
                                         : LC_ROUTING_MODE_ROOM)->value_nick;
    g_type_class_unref(cls);

    /* The GEnumValue table is static storage; the nick outlives the ref. */
    return nick;
}

/* The entry named @id in the top-level list @list (computers, browsers), or NULL. */
static YamlNode *
list_entry(ClawtConfig *config, const gchar *list, const gchar *id)
{
    YamlNode *entries;
    YamlSequence *sequence;
    guint i;

    if (config == NULL || id == NULL || *id == '\0')
        return NULL;

    entries = node_at_path(config->root, list, FALSE);
    if (entries == NULL || yaml_node_get_node_type(entries) != YAML_NODE_SEQUENCE)
        return NULL;

    sequence = yaml_node_get_sequence(entries);
    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (element != NULL && yaml_node_get_node_type(element) == YAML_NODE_MAPPING &&
            g_strcmp0(member_string(yaml_node_get_mapping(element), "id"), id) == 0)
            return element;
    }

    return NULL;
}

/* The computers: entry named @id, or NULL. */
static YamlNode *
computer_entry(ClawtConfig *config, const gchar *id)
{
    return list_entry(config, "computers", id);
}

/*
 * Where an agent's key is read from.
 *
 * With computer.use set, every other computer.* key comes from the shared
 * machine's entry under computers:, read with the agent-relative spelling
 * minus its `computer.` prefix -- so every getter, every backend and every
 * client that reads `computer.type` of an agent sees the shared machine
 * without knowing there is one. Anything else is the agent's own node.
 */
static YamlNode *
agent_node_for_key(ClawtAgentConfig *self, const gchar *key, const gchar **out_key)
{
    YamlNode *entry;

    *out_key = key;

    /*
     * The same rule for a shared browser, except that `use` alone does not
     * decide it: `mode` says whether the agent is on a shared session at
     * all, and both stay the agent's own, since they are about the agent.
     * So does `secrets`: which vault entries an agent may have filled is
     * a grant to the agent, and reading it off the shared entry would
     * hand every agent on the session whatever the entry listed.
     */
    if (AGENT_OWNER(self) != NULL && key != NULL && g_str_has_prefix(key, "browser.") &&
        g_strcmp0(key, "browser.use") != 0 && g_strcmp0(key, "browser.mode") != 0 &&
        g_strcmp0(key, "browser.secrets") != 0 &&
        g_strcmp0(lookup_string(self->node, "browser.mode"), "shared") == 0) {
        entry = list_entry(AGENT_OWNER(self), "browsers",
                           lookup_string(self->node, "browser.use"));
        if (entry == NULL)
            return self->node;
        *out_key = key + strlen("browser.");
        return entry;
    }

    /*
     * computer.confine_tools stays the agent's own as well: it is about
     * the agent's CLI, not the machine, and one agent on a shared box
     * being confined says nothing about the others.  computer.agent_socket
     * is whose socket goes in, which is one agent's by definition.
     */
    if (AGENT_OWNER(self) == NULL || key == NULL || !g_str_has_prefix(key, "computer.") ||
        g_strcmp0(key, "computer.use") == 0 ||
        g_strcmp0(key, "computer.confine_tools") == 0 ||
        g_strcmp0(key, "computer.agent_socket") == 0)
        return self->node;

    entry = computer_entry(AGENT_OWNER(self), lookup_string(self->node, "computer.use"));

    /* Named and not declared: validation shadows the agent; read its own. */
    if (entry == NULL)
        return self->node;

    *out_key = key + strlen("computer.");
    return entry;
}

GPtrArray *
clawt_config_get_browser_ids(ClawtConfig *self)
{
    GPtrArray *out;
    YamlNode *entries;
    YamlSequence *sequence;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    out = g_ptr_array_new_with_free_func(g_free);
    entries = node_at_path(self->root, "browsers", FALSE);
    if (entries == NULL || yaml_node_get_node_type(entries) != YAML_NODE_SEQUENCE)
        return out;

    sequence = yaml_node_get_sequence(entries);
    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        const gchar *id;

        if (element == NULL || yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;
        id = member_string(yaml_node_get_mapping(element), "id");
        if (id != NULL && clawt_is_valid_id(id))
            g_ptr_array_add(out, g_strdup(id));
    }

    return out;
}

GPtrArray *
clawt_config_get_computer_ids(ClawtConfig *self)
{
    GPtrArray *out;
    YamlNode *computers;
    YamlSequence *sequence;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    out = g_ptr_array_new_with_free_func(g_free);
    computers = node_at_path(self->root, "computers", FALSE);
    if (computers == NULL || yaml_node_get_node_type(computers) != YAML_NODE_SEQUENCE)
        return out;

    sequence = yaml_node_get_sequence(computers);
    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        const gchar *id;

        if (element == NULL || yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;
        id = member_string(yaml_node_get_mapping(element), "id");
        if (id != NULL && clawt_is_valid_id(id))
            g_ptr_array_add(out, g_strdup(id));
    }

    return out;
}

gboolean
clawt_config_has_computer(ClawtConfig *self, const gchar *computer_id)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    return computer_entry(self, computer_id) != NULL;
}

const gchar *
clawt_config_get_computer_string(ClawtConfig *self, const gchar *computer_id,
                                 const gchar *key)
{
    YamlNode *entry;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    g_return_val_if_fail(key != NULL, NULL);

    entry = computer_entry(self, computer_id);
    return entry != NULL ? lookup_string(entry, key) : NULL;
}

const gchar *
clawt_agent_config_get_string(ClawtAgentConfig *self, const gchar *key)
{
    const gchar *fleet_key;
    const gchar *value;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    {
        const gchar *path = key;
        YamlNode *node = agent_node_for_key(self, key, &path);

        value = lookup_string(node, path);
        if (value != NULL)
            return value;
    }

    /*
     * Which fleet key this falls back to comes from the schema, not from
     * a list here. There were two such lists -- this one and the mailbox
     * one in clawt-agent-manager.c -- and between them they were the only
     * thing that knew an agent's spelling for a fleet option, which is
     * why the daemon could not report those options to a client at all.
     */
    fleet_key = clawt_config_schema_fleet_key_for(key);

    /*
     * A role's default comes before the fleet's -- but only before the
     * fleet's *default*: a fleet value somebody wrote applies to every
     * agent, coordinating or not.
     */
    if (fleet_key == NULL ||
        !clawt_config_has_key(agent_fleet(self), fleet_key)) {
        value = context_role_default(self, key);

        if (value != NULL)
            return value;
    }

    if (fleet_key != NULL) {
        value = clawt_config_get_string(agent_fleet(self), fleet_key);

        if (value != NULL)
            return value;
    }

    /*
     * The chief of staff may spawn ephemeral agents (0.55.0) and keep the
     * office (0.58.0) unless told otherwise; the schema's default, false,
     * is everybody else's.  Both
     * spellings of the chief count, as routing_mode_role_default() does.
     */
    if (g_strcmp0(key, "tools.ephemeral") == 0 ||
        g_strcmp0(key, "tools.office") == 0) {
        gboolean chief = clawt_agent_config_get_boolean(self, "chief_of_staff");

        if (!chief && AGENT_OWNER(self) != NULL)
            chief = g_strcmp0(clawt_config_get_string(AGENT_OWNER(self),
                                                      "orchestration.chief_of_staff"),
                              lookup_string(self->node, "id")) == 0;
        if (chief)
            return "true";
    }

    /* Role-dependent default -- see routing_mode_role_default(). */
    if (g_strcmp0(key, "session.routing_mode") == 0) {
        value = routing_mode_role_default(self);

        if (value != NULL)
            return value;
    }

    return agent_schema_default(key);
}

ClawtConfig *
clawt_agent_config_get_config(ClawtAgentConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return AGENT_OWNER(self);
}

gchar *
clawt_agent_config_get_path_value(ClawtAgentConfig *self, const gchar *key)
{
    return clawt_expand_path(clawt_agent_config_get_string(self, key));
}

gboolean
clawt_agent_config_get_boolean(ClawtAgentConfig *self, const gchar *key)
{
    return string_to_boolean(clawt_agent_config_get_string(self, key), FALSE);
}

gint64
clawt_agent_config_get_int(ClawtAgentConfig *self, const gchar *key)
{
    const gchar *value = clawt_agent_config_get_string(self, key);

    return (value != NULL) ? g_ascii_strtoll(value, NULL, 10) : 0;
}

gint
clawt_agent_config_get_enum(ClawtAgentConfig *self, const gchar *key)
{
    const ClawtSchemaEntry *entry;
    const gchar *nick;
    gint value = 0;

    g_return_val_if_fail(self != NULL, 0);

    entry = agent_schema_entry(key);

    if (entry == NULL || entry->enum_type == NULL)
        return 0;

    nick = clawt_agent_config_get_string(self, key);
    if (nick != NULL && clawt_enum_from_nick(entry->enum_type(), nick, &value))
        return value;

    /*
     * A misspelt value is read as what the agent would have had without
     * it: the fleet's own value when the option is inherited, then the
     * agents.* row's default, then the fleet key's default.
     *
     * An inherited option -- computer.type, runtime.restart -- has no
     * default on the agents.* row, because the answer lives in
     * `defaults:`.  So a misspelt value on an agent fell past a NULL
     * and returned 0, which is a real value of each of these types:
     * `computer.type: cotainer` read as `none`, and the agent came up
     * with no computer rather than with the fleet's.  Then it fell to
     * the fleet key's *schema* default rather than the fleet's
     * configured one: with `defaults.computer: container`, still `none`
     * (VENTURE #795).
     */
    {
        const gchar *fleet_key = clawt_config_schema_fleet_key_for(key);
        const ClawtSchemaEntry *fleet = (fleet_key != NULL)
                                        ? clawt_config_schema_lookup(fleet_key)
                                        : NULL;
        ClawtConfig *owner = AGENT_OWNER(self);
        const gchar *configured = (owner != NULL && fleet_key != NULL)
                                  ? clawt_config_get_string(owner, fleet_key)
                                  : NULL;

        if (configured != NULL &&
            clawt_enum_from_nick(entry->enum_type(), configured, &value))
            return value;

        if (entry->default_value != NULL &&
            clawt_enum_from_nick(entry->enum_type(), entry->default_value,
                                 &value))
            return value;

        if (fleet != NULL && fleet->default_value != NULL &&
            clawt_enum_from_nick(entry->enum_type(), fleet->default_value,
                                 &value))
            return value;
    }

    return 0;
}

static GStrv
node_to_strv(YamlNode *node)
{
    YamlSequence *sequence;
    GPtrArray *out;
    guint i;
    guint length;

    if (node == NULL)
        return NULL;

    /*
     * A lone scalar is a list of one.
     *
     * `allow_paths: /srv/data` is what a person writes by hand for a key
     * they have only ever seen hold one thing, and refusing it did not
     * fail -- it parsed the value, discarded it, and handed back the
     * schema default. For allow_paths that default is unset, so an
     * operator's confinement was silently replaced by an empty
     * allowlist.
     *
     * Not split on commas. The writer no longer produces a comma-joined
     * scalar for a list key, and a path is allowed to contain a comma --
     * splitting here would make such a path unwritable in exchange for
     * guessing at a spelling nothing emits.
     *
     * An empty scalar stays unset rather than becoming a list holding
     * "". `tools.allow:` with nothing after it is a key somebody started
     * and left, and the difference between an empty allowlist and an
     * absent one is the whole point of the key.
     */
    if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
        const gchar *only = yaml_node_get_string(node);

        if (only == NULL || *only == '\0')
            return NULL;

        out = g_ptr_array_new_with_free_func(g_free);
        g_ptr_array_add(out, g_strdup(only));
        g_ptr_array_add(out, NULL);
        return (GStrv)g_ptr_array_free(out, FALSE);
    }

    if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
        return NULL;

    sequence = yaml_node_get_sequence(node);
    length = yaml_sequence_get_length(sequence);
    out = g_ptr_array_new_with_free_func(g_free);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        const gchar *value;

        if (element == NULL ||
            yaml_node_get_node_type(element) != YAML_NODE_SCALAR)
            continue;

        value = yaml_node_get_string(element);
        if (value != NULL)
            g_ptr_array_add(out, g_strdup(value));
    }

    g_ptr_array_add(out, NULL);
    return (GStrv)g_ptr_array_free(out, FALSE);
}

GStrv
clawt_agent_config_get_string_list(ClawtAgentConfig *self, const gchar *key)
{
    GStrv value;
    const gchar *fallback;

    g_return_val_if_fail(self != NULL, NULL);

    {
        const gchar *path = key;
        YamlNode *node = agent_node_for_key(self, key, &path);

        value = node_to_strv(node_at_path(node, path, FALSE));
    }

    if (value != NULL)
        return value;

    /*
     * Then the fleet's value, for an option that has one.
     *
     * This step was missing here and present in every other getter, so
     * `memories.readers` set fleet-wide reached no agent at all -- the
     * only list among the options an agent can inherit, and the only
     * getter that did not look.
     */
    {
        const gchar *fleet_key = clawt_config_schema_fleet_key_for(key);

        if (fleet_key != NULL) {
            value = clawt_config_get_string_list(agent_fleet(self), fleet_key);

            if (value != NULL)
                return value;
        }
    }

    /*
     * A list falls back to the schema's default like every other type.
     *
     * It used not to, and it was the only getter that did not -- so a
     * default declared in the schema appeared in the generated files,
     * was documented, and was never once handed to the code that asked
     * for it. Defaults are comma-separated in the table, which is the
     * same spelling the generator renders from.
     */
    fallback = agent_schema_default(key);

    if (fallback == NULL)
        return NULL;

    return g_strsplit(fallback, ",", -1);
}

gboolean
clawt_agent_config_validate_computer(ClawtAgentConfig *self, GError **error)
{
    g_autofree gchar *image = NULL;

    g_return_val_if_fail(self != NULL, FALSE);

    /*
     * A container's limits, as it will have them -- its own, its team's,
     * the fleet's -- so an agent created with cpus=64 on a 20-CPU host is
     * refused, naming the key, rather than made with a limit that is then
     * warned about and dropped at every start.
     */
    {
        gint type = clawt_agent_config_get_enum(self, "computer.type");

        if (type == CLAWT_COMPUTER_CONTAINER ||
            type == CLAWT_COMPUTER_DISTROBOX) {
            g_autoptr(ClawtContainerLimits) limits =
                clawt_container_limits_new();
            guint i;

            for (i = 0; i < CLAWT_CONTAINER_LIMIT_KEYS; i++) {
                const gchar *key = clawt_container_limit_key_nth(i);

                if (!clawt_container_limits_set_key(
                        limits, key,
                        clawt_agent_config_get_container_limit(self, key,
                                                               NULL, NULL),
                        error))
                    return FALSE;
            }

            if (!clawt_container_limits_validate(limits, error))
                return FALSE;
        }
    }

    if (clawt_agent_config_get_enum(self, "computer.type") !=
        CLAWT_COMPUTER_VM)
        return TRUE;

    /*
     * Refused here rather than at the hypervisor, which reports a
     * malformed screen size as a domain that will not define -- an error
     * about XML, a long way from the line somebody typed.
     */
    {
        const gchar *resolution =
            clawt_agent_config_get_string(self, "computer.vm.resolution");

        if (resolution != NULL && *resolution != '\0' &&
            !clawt_vm_computer_parse_resolution(resolution, NULL, NULL)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "computer.vm.resolution is '%s', which is not a "
                        "screen size. Write it as WIDTHxHEIGHT, between "
                        "640x480 and 16384x16384 -- for example 1920x1080.",
                        resolution);
            return FALSE;
        }
    }

    /*
     * GDM will not log root in, so a guest given root as its desktop
     * account stopped at a login prompt with nothing said on the host
     * (VENTURE #908 item 13).  Unset, the account is chosen for you.
     */
    if (g_strcmp0(clawt_agent_config_get_string(self,
                                                "computer.vm.desktop.user"),
                  "root") == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "computer.vm.desktop.user cannot be root: GDM "
                            "refuses to log root in, so the guest would "
                            "stop at a login prompt. Leave it unset (the "
                            "account is then `clawt`, or computer.vm."
                            "ssh_user when that is not root) or name "
                            "another account.");
        return FALSE;
    }

    image = clawt_agent_config_get_path_value(self, "computer.vm.image");

    if (image != NULL && *image != '\0')
        return TRUE;

    g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "a VM needs a disk image to boot: set "
                        "computer.vm.image. `clawtilla image vm get "
                        "fedora-45` fetches one, or pick one from the Disk "
                        "image row when creating the agent.");

    return FALSE;
}

gboolean
clawt_agent_config_has_key(ClawtAgentConfig *self, const gchar *key)
{
    g_return_val_if_fail(self != NULL, FALSE);

    {
        const gchar *path = key;
        YamlNode *node = agent_node_for_key(self, key, &path);

        return node_at_path(node, path, FALSE) != NULL;
    }
}

static gboolean
set_scalar(YamlNode *root, const gchar *key, YamlNode *value,
           const gchar *schema_key)
{
    g_auto(GStrv) parts = NULL;
    YamlNode *parent;
    g_autofree gchar *parent_path = NULL;
    const gchar *leaf;
    gchar *last_dot;

    if (root == NULL || key == NULL)
        return FALSE;

    parent_path = g_strdup(key);
    last_dot = strrchr(parent_path, '.');

    if (last_dot != NULL) {
        *last_dot = '\0';
        leaf = last_dot + 1;
        parent = node_at_path(root, parent_path, TRUE);
    } else {
        leaf = key;
        parent = root;
    }

    if (parent == NULL ||
        yaml_node_get_node_type(parent) != YAML_NODE_MAPPING)
        return FALSE;

    yaml_mapping_set_member(yaml_node_get_mapping(parent), leaf, value);

    if (schema_key != NULL)
        apply_schema_comment(
            yaml_mapping_get_member(yaml_node_get_mapping(parent), leaf),
            schema_key);

    return TRUE;
}

/*
 * Adds one mount to computer.mounts, creating the sequence if needed.
 *
 * clawt_agent_config_set_string() cannot express a list -- it writes a
 * scalar at a dotted path. Without this the mount list could be read
 * but never written, so declaring a shared folder meant editing the
 * YAML by hand and no client offered it at all.
 *
 * This said "mounts are the only list an agent's configuration holds",
 * which was true when it was written and stopped being true the moment
 * persona.identity_files arrived. Nobody noticed, so every list added
 * after mounts was written as a scalar and read back as the schema
 * default. clawt_agent_config_set_string_list() is the general answer;
 * this stays because a mount is a mapping rather than a string.
 */
/*
 * Appends a mount to a `mounts:` sequence, creating it if absent.
 *
 * @owner_path names the mapping the list hangs off -- "computer" for an
 * agent, "defaults" for the fleet -- so one writer serves both. The
 * alternative was a second copy of thirty lines of yaml-glib, which is
 * where the (transfer none) trap below would have been reintroduced.
 */
static gboolean
add_mount_to_node(YamlNode    *root,
                  const gchar *owner_path,
                  ClawtMount  *mount)
{
    g_autoptr(YamlMapping) mapping = NULL;
    g_autoptr(YamlNode) element = NULL;
    YamlNode *computer;

    g_return_val_if_fail(mount != NULL, FALSE);
    g_return_val_if_fail(clawt_mount_get_target(mount) != NULL, FALSE);

    computer = node_at_path(root, owner_path, TRUE);

    if (computer == NULL ||
        yaml_node_get_node_type(computer) != YAML_NODE_MAPPING)
        return FALSE;

    mapping = yaml_mapping_new();

    if (clawt_mount_get_source(mount) != NULL) {
        g_autoptr(YamlNode) value =
            yaml_node_new_string(clawt_mount_get_source(mount));

        yaml_mapping_set_member(mapping, "source", value);
    }

    {
        g_autoptr(YamlNode) value =
            yaml_node_new_string(clawt_mount_get_target(mount));

        yaml_mapping_set_member(mapping, "target", value);
    }

    {
        g_autoptr(YamlNode) value = yaml_node_new_string(
            clawt_enum_to_nick(CLAWT_TYPE_MOUNT_MODE,
                               clawt_mount_get_mode(mount)));

        yaml_mapping_set_member(mapping, "mode", value);
    }

    if (clawt_mount_get_mount_type(mount) != CLAWT_MOUNT_BIND) {
        g_autoptr(YamlNode) value = yaml_node_new_string(
            clawt_enum_to_nick(CLAWT_TYPE_MOUNT_TYPE,
                               clawt_mount_get_mount_type(mount)));

        yaml_mapping_set_member(mapping, "type", value);
    }

    {
        /*
         * Always written, including "none".  A reader should be able to
         * see what will happen to the labels without knowing which way
         * an absent key falls.
         */
        g_autoptr(YamlNode) value = yaml_node_new_string(
            clawt_enum_to_nick(CLAWT_TYPE_RELABEL,
                               clawt_mount_get_relabel(mount)));

        yaml_mapping_set_member(mapping, "relabel", value);
    }

    if (clawt_mount_get_size(mount) != NULL) {
        g_autoptr(YamlNode) value =
            yaml_node_new_string(clawt_mount_get_size(mount));

        yaml_mapping_set_member(mapping, "size", value);
    }

    /*
     * Only when they are not what an absent key already means, and
     * always when they are not.
     *
     * Both are read back by mounts_from_node() and both arrive on the
     * wire in clawt_daemon_mount_from_payload(), and neither was
     * written -- so `agent mount add --create --required=false` was
     * validated, saved and reported as added, and came back on the next
     * reload as `create: false, required: true`, which is the opposite
     * of both.  A mount is written here and read there; whatever one
     * end understands, the other has to be able to say.
     */
    if (clawt_mount_get_create(mount)) {
        g_autoptr(YamlNode) value = yaml_node_new_string("true");

        yaml_mapping_set_member(mapping, "create", value);
    }

    if (!clawt_mount_get_required(mount)) {
        g_autoptr(YamlNode) value = yaml_node_new_string("false");

        yaml_mapping_set_member(mapping, "required", value);
    }

    /*
     * Only when it is not ALL. Writing `scope: all` into every entry
     * would be noise in a file people read, and ALL is what an entry
     * without it already means.
     */
    if (clawt_mount_get_scope(mount) != CLAWT_SCOPE_ALL) {
        g_autoptr(YamlNode) value = yaml_node_new_string(
            clawt_enum_to_nick(CLAWT_TYPE_SCOPE,
                               clawt_mount_get_scope(mount)));

        yaml_mapping_set_member(mapping, "scope", value);
    }

    {
        static const struct {
            const gchar         *key;
            const gchar * const *(*get)(ClawtMount *);
        } lists[] = {
            { "agents", clawt_mount_get_agents },
            { "teams", clawt_mount_get_teams }
        };
        gsize l;

        for (l = 0; l < G_N_ELEMENTS(lists); l++) {
            const gchar *const *items = lists[l].get(mount);
            g_autoptr(YamlNode) seq = NULL;
            gsize k;

            if (items == NULL || items[0] == NULL)
                continue;

            seq = yaml_node_new_sequence(NULL);

            for (k = 0; items[k] != NULL; k++) {
                g_autoptr(YamlNode) item = yaml_node_new_string(items[k]);

                yaml_sequence_add_element(yaml_node_get_sequence(seq), item);
            }

            yaml_mapping_set_member(mapping, lists[l].key, seq);
        }
    }

    element = yaml_node_new_mapping(mapping);
    if (!clawt_config_list_add(computer, "mounts", element, NULL))
        return FALSE;

    return TRUE;
}

gboolean
clawt_agent_config_add_mount(ClawtAgentConfig *self, ClawtMount *mount)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return add_mount_to_node(self->node, "computer", mount);
}

gboolean
clawt_config_add_default_mount(ClawtConfig *self, ClawtMount *mount)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    return add_mount_to_node(self->root, "defaults", mount);
}

/*
 * Removes the mount with this target.
 *
 * Keyed on the target rather than the source, because the target is
 * what has to be unique -- two sources cannot occupy one path inside
 * the computer, and validation already refuses that.
 */
static gboolean
remove_mount_from_node(YamlNode    *root,
                       const gchar *path,
                       const gchar *target)
{
    YamlNode *list;
    YamlSequence *sequence;
    guint i;

    g_return_val_if_fail(target != NULL, FALSE);

    list = node_at_path(root, path, FALSE);

    if (list == NULL || yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
        return FALSE;

    sequence = yaml_node_get_sequence(list);

    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "target"),
                      target) == 0) {
            /* void upstream: it either removes or warns. */
            yaml_sequence_remove_element(sequence, i);

            /*
             * And the key itself once the last one goes.
             *
             * `mounts: []` and no `mounts:` key mean the same thing to
             * every reader here -- mounts_from_node() answers with an
             * empty list either way, and the factory merges the fleet's
             * defaults in regardless -- but they do not read the same
             * to a person, and the file is one people edit.  Somebody
             * removing their only shared folder and finding `mounts:
             * []` where the key used to be read it as "this agent now
             * declares that it has none", spent an evening on a
             * disappearance that had not happened, and hand-edited the
             * file to get back a state the CLI had no way to express.
             *
             * So the client can express it: removing the last mount
             * leaves the key absent, which is what it was before the
             * first one was added.
             */
            if (yaml_sequence_get_length(sequence) == 0) {
                g_autofree gchar *parent_path = NULL;
                const gchar *leaf = strrchr(path, '.');
                YamlNode *parent;

                if (leaf != NULL) {
                    parent_path = g_strndup(path, (gsize)(leaf - path));
                    parent = node_at_path(root, parent_path, FALSE);
                    leaf++;
                } else {
                    parent = root;
                    leaf = path;
                }

                if (parent != NULL &&
                    yaml_node_get_node_type(parent) == YAML_NODE_MAPPING)
                    yaml_mapping_remove_member(yaml_node_get_mapping(parent),
                                                leaf);
            }

            return TRUE;
        }
    }

    return FALSE;
}

gboolean
clawt_agent_config_remove_mount(ClawtAgentConfig *self, const gchar *target)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return remove_mount_from_node(self->node, "computer.mounts", target);
}

gboolean
clawt_config_remove_default_mount(ClawtConfig *self, const gchar *target)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    return remove_mount_from_node(self->root, "defaults.mounts", target);
}

gboolean
clawt_agent_config_set_string(ClawtAgentConfig *self,
                              const gchar      *key,
                              const gchar      *value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);

    node = (value != NULL) ? yaml_node_new_string(value)
                           : yaml_node_new_null();
    schema_key = g_strdup_printf("agents.%s", key);

    return set_scalar(self->node, key, node, schema_key);
}

/*
 * Writes a dotted-path key as a YAML sequence.
 *
 * clawt_agent_config_set_string() writes a scalar, and
 * node_to_strv() refuses anything that is not a sequence -- so a list
 * set through it was accepted, saved to the file, and then silently
 * read back as the schema default. `agent set fai
 * persona.identity_files SOUL.md,USER.md` did exactly that: the CLI
 * echoed the value, clawtilla.yaml held it, and the agent loaded the
 * seven .org files it would have loaded anyway.
 *
 * The comment on clawt_agent_config_add_mount() saying mounts are the
 * only list an agent's configuration holds was true when it was
 * written and stopped being true when persona.identity_files was
 * added. A second list is what this exists for.
 */
gboolean
clawt_agent_config_set_string_list(ClawtAgentConfig   *self,
                                   const gchar        *key,
                                   const gchar *const *values)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;
    gsize i;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    if (values == NULL || values[0] == NULL) {
        node = yaml_node_new_null();
    } else {
        /*
         * NULL, not a fresh sequence: yaml_node_new_sequence() takes
         * its argument (transfer none) and refs it, so one made here
         * would leak this function's reference every call.
         */
        node = yaml_node_new_sequence(NULL);

        for (i = 0; values[i] != NULL; i++)
            yaml_sequence_add_string_element(yaml_node_get_sequence(node),
                                             values[i]);
    }

    schema_key = g_strdup_printf("agents.%s", key);

    return set_scalar(self->node, key, node, schema_key);
}

/*
 * Writes a value given as text, as whatever the schema says the key is.
 *
 * Every caller that takes a setting as a string -- the `agent set` IPC
 * handler, the create_agent tool -- had to decide for itself whether
 * that string was a list, and a caller that did not decide called
 * clawt_agent_config_set_string() and wrote a scalar. node_to_strv()
 * then read the key back as its default, so the value was accepted,
 * echoed to whoever set it, saved to the file, and never used.
 *
 * `agent set` grew the schema check for that reason; create_agent never
 * had it, so `allow_paths` given at creation reached the sandbox as an
 * empty allowlist. There is one right answer, the schema holds it, and
 * this is the one place that asks -- rather than a second copy that can
 * drift from the first.
 */
gboolean
clawt_agent_config_set_from_string(ClawtAgentConfig *self,
                                   const gchar      *key,
                                   const gchar      *value)
{
    const ClawtSchemaEntry *entry;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    /*
     * Through the same resolver the getters use, so `mailbox.max_depth`
     * -- the schema's `orchestration.mailbox.max_depth` -- is judged and
     * written as the number it is.
     */
    entry = agent_schema_entry(key);

    /*
     * Refused here and not only where a client's text arrives: create,
     * the designer, a pack and a removed agent's record all write through
     * this one function, and each of them saved `abc` for a number, said
     * so, and ran with 0.
     */
    if (!clawt_agent_config_check_text(key, value, NULL))
        return FALSE;

    if (entry != NULL && value != NULL && *value != '\0') {
        gboolean flag = FALSE;
        gint64 number = 0;

        if (entry->type == CLAWT_SCHEMA_BOOLEAN &&
            clawt_boolean_from_text(value, &flag))
            return clawt_agent_config_set_boolean(self, key, flag);

        if (entry->type == CLAWT_SCHEMA_INT &&
            g_ascii_string_to_signed(value, 10, G_MININT64, G_MAXINT64,
                                     &number, NULL))
            return clawt_agent_config_set_int(self, key, number);
    }

    /*
     * The one list of mappings that has a text spelling.  Written as a
     * scalar, `model.fallbacks` would be saved and read back as no
     * fallbacks at all -- the same accepted-and-ignored failure the
     * string-list branch below exists to prevent.  A value that does not
     * parse is refused rather than half-written; `agent.set` checks it
     * first and says why.
     */
    if (entry != NULL && entry->type == CLAWT_SCHEMA_LIST_OF &&
        g_strcmp0(key, "model.fallbacks") == 0) {
        g_autoptr(GPtrArray) fallbacks =
            clawt_model_fallback_parse_list(value, NULL);

        if (fallbacks == NULL)
            return FALSE;

        return clawt_agent_config_set_fallbacks(self, fallbacks);
    }

    if (entry == NULL || entry->type != CLAWT_SCHEMA_STRING_LIST)
        return clawt_agent_config_set_string(self, key, value);

    /*
     * A command's argv is split into words, not on commas: an argument
     * may hold a comma, and a list of words is what a person typing a
     * command into a text field means. A line that would need a shell is
     * refused here too, so a caller that skipped the check where the
     * value arrived still cannot store an operator as an argument.
     */
    if (entry->flags & CLAWT_SCHEMA_FLAG_ARGV) {
        g_auto(GStrv) words = clawt_command_line_split(value, NULL);

        if (words == NULL)
            return FALSE;

        return clawt_agent_config_set_string_list(
            self, key, words[0] != NULL ? (const gchar *const *)words : NULL);
    }

    /*
     * Comma-separated, which is how the schema table spells a list
     * default and therefore the one spelling a person has already seen.
     * Blanks are trimmed so "a, b" and "a,b" mean the same thing.
     */
    {
        g_auto(GStrv) values = NULL;

        if (value != NULL && *value != '\0') {
            guint i;

            values = g_strsplit(value, ",", -1);

            for (i = 0; values[i] != NULL; i++)
                g_strstrip(values[i]);
        }

        return clawt_agent_config_set_string_list(
            self, key, (const gchar *const *)values);
    }
}

/*
 * Replaces everything in @target with a copy of everything in @source.
 *
 * The node itself is not swapped, because it is not ours: it hangs off
 * the document the whole fleet's configuration was parsed into, and the
 * agent holds it unowned.  Only its contents move.
 *
 * The member names are duplicated before anything is removed.  The list
 * yaml_mapping_get_members() hands back borrows its strings from the
 * mapping, so removing a member frees a name still on the list -- which
 * is a use-after-free on the very next iteration and reads, from the
 * outside, as a rollback that dropped a random subset of the keys.
 */
static void
replace_mapping_contents(YamlNode *target, YamlNode *source)
{
    YamlMapping *destination;
    YamlMapping *origin;
    g_auto(GStrv) names = NULL;
    GList *members;
    GList *l;
    guint count;
    guint i;

    if (target == NULL || source == NULL)
        return;

    if (yaml_node_get_node_type(target) != YAML_NODE_MAPPING ||
        yaml_node_get_node_type(source) != YAML_NODE_MAPPING)
        return;

    destination = yaml_node_get_mapping(target);
    origin = yaml_node_get_mapping(source);

    members = yaml_mapping_get_members(destination);
    names = g_new0(gchar *, g_list_length(members) + 1);

    for (l = members, i = 0; l != NULL; l = l->next, i++)
        names[i] = g_strdup(l->data);

    g_list_free(members);

    for (i = 0; names[i] != NULL; i++)
        yaml_mapping_remove_member(destination, names[i]);

    /*
     * By index rather than by name, so the keys go back in the order the
     * copy has them.  A mapping keeps its insertion order and the file is
     * written from it, so re-adding them in any other order would rewrite
     * somebody's agent block on the next save for no reason.
     */
    count = yaml_mapping_get_size(origin);

    for (i = 0; i < count; i++) {
        const gchar *name = yaml_mapping_get_key(origin, i);
        YamlNode *value = yaml_mapping_get_value(origin, i);
        g_autoptr(YamlNode) copy = NULL;

        if (name == NULL || value == NULL)
            continue;

        copy = yaml_node_copy(value);
        yaml_mapping_set_member(destination, name, copy);
    }
}

void
clawt_agent_config_begin_change(ClawtAgentConfig *self)
{
    g_return_if_fail(self != NULL);

    g_clear_pointer(&self->snapshot, yaml_node_unref);

    if (self->node != NULL)
        self->snapshot = yaml_node_copy(self->node);
}

void
clawt_agent_config_commit_change(ClawtAgentConfig *self)
{
    g_return_if_fail(self != NULL);

    g_clear_pointer(&self->snapshot, yaml_node_unref);
}

void
clawt_agent_config_rollback_change(ClawtAgentConfig *self)
{
    g_return_if_fail(self != NULL);

    if (self->snapshot == NULL)
        return;

    replace_mapping_contents(self->node, self->snapshot);
    g_clear_pointer(&self->snapshot, yaml_node_unref);
}

gboolean
clawt_agent_config_set_boolean(ClawtAgentConfig *self,
                               const gchar      *key,
                               gboolean          value)
{
    g_autoptr(YamlNode) node = yaml_node_new_boolean(value);
    g_autofree gchar *schema_key = g_strdup_printf("agents.%s", key);

    g_return_val_if_fail(self != NULL, FALSE);

    /*
     * Booleans and numbers are written plain so they come back as booleans
     * and numbers.  yaml-glib preserves scalar style, so a quoted "true"
     * would round-trip as the string "true" -- which reads identically and
     * behaves differently.
     */
    yaml_node_set_scalar_style(node, YAML_SCALAR_STYLE_PLAIN);

    return set_scalar(self->node, key, node, schema_key);
}

gboolean
clawt_agent_config_set_int(ClawtAgentConfig *self,
                           const gchar      *key,
                           gint64            value)
{
    g_autoptr(YamlNode) node = yaml_node_new_int(value);
    g_autofree gchar *schema_key = g_strdup_printf("agents.%s", key);

    g_return_val_if_fail(self != NULL, FALSE);

    yaml_node_set_scalar_style(node, YAML_SCALAR_STYLE_PLAIN);

    return set_scalar(self->node, key, node, schema_key);
}

gchar *
clawt_agent_config_get_workspace(ClawtAgentConfig *self)
{
    const gchar *configured;
    g_autofree gchar *root = NULL;

    g_return_val_if_fail(self != NULL, NULL);

    configured = lookup_string(self->node, "workspace");
    if (configured != NULL)
        return clawt_expand_path(configured);

    root = clawt_config_get_path_value(agent_fleet(self), "defaults.workspace_root");
    if (root == NULL)
        return NULL;

    return g_build_filename(root, self->id, NULL);
}

/*
 * A socket check re-reads the same list the caller is about to read.
 * The scope warning below is once per real read. A second parse that
 * only asks whether a source covers a socket must not say it again,
 * or a test that expects the one warning aborts on the repeat.
 */
static gint mount_warning_depth = 0;

void
clawt_config_mount_warnings_push(void)
{
    mount_warning_depth++;
}

void
clawt_config_mount_warnings_pop(void)
{
    if (mount_warning_depth > 0)
        mount_warning_depth--;
}

/*
 * Reads a `mounts:` sequence, wherever it lives.
 *
 * One reader for the per-agent list and the fleet defaults, because two
 * would differ exactly once -- and the case they would differ on is the
 * relabel default below, where getting it wrong makes every shared
 * folder unreadable inside the container with an error that says
 * "permission denied" and nothing about labels.
 */
static GPtrArray *
mounts_from_node(YamlNode *root, const gchar *path)
{
    YamlNode *node;
    YamlSequence *sequence;
    GPtrArray *out;
    guint i;
    guint length;

    out = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);

    node = node_at_path(root, path, FALSE);
    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
        return out;

    sequence = yaml_node_get_sequence(node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        YamlMapping *mapping;
        ClawtMount *mount;
        const gchar *source;
        const gchar *target;
        const gchar *nick;
        gint value = 0;

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        mapping = yaml_node_get_mapping(element);
        source = member_string(mapping, "source");
        target = member_string(mapping, "target");

        if (target == NULL)
            continue;

        mount = clawt_mount_new(source, target);

        nick = member_string(mapping, "mode");
        if (nick != NULL &&
            clawt_enum_from_nick(CLAWT_TYPE_MOUNT_MODE, nick, &value))
            clawt_mount_set_mode(mount, (ClawtMountMode)value);

        nick = member_string(mapping, "type");
        if (nick != NULL &&
            clawt_enum_from_nick(CLAWT_TYPE_MOUNT_TYPE, nick, &value))
            clawt_mount_set_mount_type(mount, (ClawtMountType)value);

        /*
         * Absent means shared, not none.
         *
         * A schema default only applies to a scalar at a dotted path;
         * nothing applies one to a member of a list, so an entry
         * written without `relabel` came back as none -- and on an
         * SELinux system an unlabelled bind mount is visible inside the
         * container with every access denied. Every shared folder
         * anyone declared failed with permission denied, which reads
         * like a permissions bug rather than a labelling one.
         */
        nick = member_string(mapping, "relabel");

        if (nick == NULL)
            clawt_mount_set_relabel(mount, CLAWT_RELABEL_SHARED);
        else if (clawt_enum_from_nick(CLAWT_TYPE_RELABEL, nick, &value))
            clawt_mount_set_relabel(mount, (ClawtRelabel)value);

        clawt_mount_set_size(mount, member_string(mapping, "size"));

        /*
         * Who it is for. Absent is ALL, because a list under `defaults`
         * should mean what the word says -- but a scope that was
         * *written* and cannot be read reaches nobody and says so, which
         * is the same asymmetry integrations already record: a typo that
         * hands somebody's home directory to the whole fleet is far
         * worse than one that hands it to nothing.
         */
        nick = member_string(mapping, "scope");

        if (nick != NULL) {
            if (clawt_enum_from_nick(CLAWT_TYPE_SCOPE, nick, &value)) {
                clawt_mount_set_scope(mount, (ClawtScope)value);
            } else {
                if (mount_warning_depth == 0)
                    g_warning("shared folder %s: '%s' is not a scope; "
                              "reaching nobody", target, nick);
                clawt_mount_set_scope(mount, CLAWT_SCOPE_NONE);
            }
        }

        {
            g_auto(GStrv) agents =
                node_to_strv(yaml_mapping_get_member(mapping, "agents"));
            g_auto(GStrv) teams =
                node_to_strv(yaml_mapping_get_member(mapping, "teams"));

            clawt_mount_set_agents(mount,
                                   (const gchar *const *)agents);
            clawt_mount_set_teams(mount, (const gchar *const *)teams);

            /*
             * Naming agents or teams without saying `scope` means
             * `selected`. Writing a list and having it ignored because
             * the scope defaulted to ALL would be a rule that reads
             * correctly and does the opposite.
             */
            if (nick == NULL &&
                ((agents != NULL && agents[0] != NULL) ||
                 (teams != NULL && teams[0] != NULL)))
                clawt_mount_set_scope(mount, CLAWT_SCOPE_SELECTED);
        }

        clawt_mount_set_create(
            mount, string_to_boolean(member_string(mapping, "create"), FALSE));
        clawt_mount_set_required(
            mount, string_to_boolean(member_string(mapping, "required"), TRUE));

        g_ptr_array_add(out, mount);
    }

    return out;
}

GPtrArray *
clawt_agent_config_get_fallbacks(ClawtAgentConfig *self)
{
    GPtrArray *out;
    YamlNode *list;
    YamlSequence *sequence;
    guint length;
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    out = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_model_fallback_free);

    list = node_at_path(self->node, "model.fallbacks", FALSE);
    if (list == NULL || yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
        return out;

    sequence = yaml_node_get_sequence(list);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        YamlMapping *mapping;
        const gchar *provider;
        const gchar *model;

        if (element == NULL ||
            yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        mapping = yaml_node_get_mapping(element);
        provider = member_string(mapping, "provider");
        model = member_string(mapping, "model");

        if (provider == NULL || *provider == '\0' ||
            model == NULL || *model == '\0')
            continue;

        g_ptr_array_add(out, clawt_model_fallback_new(
            provider, model, member_string(mapping, "account")));
    }

    return out;
}

gboolean
clawt_agent_config_set_fallbacks(ClawtAgentConfig *self,
                                 GPtrArray        *fallbacks)
{
    g_autoptr(YamlNode) node = NULL;
    YamlNode *model;
    guint i;

    g_return_val_if_fail(self != NULL, FALSE);

    /*
     * No entries removes the key rather than writing `fallbacks: []`:
     * the two read the same to every getter and differently to the
     * person who opens the file next.
     */
    if (fallbacks == NULL || fallbacks->len == 0) {
        model = node_at_path(self->node, "model", FALSE);

        if (model != NULL &&
            yaml_node_get_node_type(model) == YAML_NODE_MAPPING)
            yaml_mapping_remove_member(yaml_node_get_mapping(model),
                                       "fallbacks");
        return TRUE;
    }

    /* NULL, not a fresh sequence: the constructor refs its argument. */
    node = yaml_node_new_sequence(NULL);

    for (i = 0; i < fallbacks->len; i++) {
        const ClawtModelFallback *entry = g_ptr_array_index(fallbacks, i);
        g_autoptr(YamlMapping) mapping = yaml_mapping_new();
        g_autoptr(YamlNode) element = NULL;

        if (entry == NULL || entry->provider == NULL || entry->model == NULL)
            continue;

        yaml_mapping_set_string_member(mapping, "provider", entry->provider);
        yaml_mapping_set_string_member(mapping, "model", entry->model);
        if (entry->account != NULL)
            yaml_mapping_set_string_member(mapping, "account", entry->account);

        element = yaml_node_new_mapping(mapping);
        yaml_sequence_add_element(yaml_node_get_sequence(node), element);
    }

    return set_scalar(self->node, "model.fallbacks", node,
                      "agents.model.fallbacks");
}

gboolean
clawt_config_check_fallbacks(ClawtConfig  *self,
                             const gchar  *provider,
                             const gchar  *account_id,
                             GPtrArray    *fallbacks,
                             GError      **error)
{
    g_autoptr(LcFailoverEntry) primary = NULL;
    g_autoptr(LcFailover) failover = NULL;
    g_autoptr(ClawtAccountSpec) own = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    if (fallbacks == NULL || fallbacks->len == 0)
        return TRUE;

    /*
     * The agent's own login, as libreclaw will see it.  An account that
     * cannot be found has its own refusal elsewhere (model.account); the
     * default login stands in here so this check says something about
     * the fallbacks rather than repeating that one.
     */
    own = clawt_config_get_account(self, account_id);
    primary = lc_failover_entry_new(provider, NULL,
                                    own != NULL ? own->config_dir : NULL,
                                    own != NULL && own->pay_per_use);
    failover = lc_failover_new(primary);

    for (i = 0; i < fallbacks->len; i++) {
        const ClawtModelFallback *entry = g_ptr_array_index(fallbacks, i);
        g_autoptr(ClawtAccountSpec) account = NULL;
        g_autoptr(LcFailoverEntry) candidate = NULL;
        g_autoptr(GError) why = NULL;
        g_autofree gchar *label = clawt_model_fallback_label(entry);

        /*
         * One the agent picker would offer: libreclaw rewrites anything
         * else to claude-code, so an entry for `openai` would quietly be
         * another Claude Code login -- exactly the rotation refused below,
         * reached by a typo.
         */
        if (clawt_model_catalog_find_provider(entry->provider) == NULL ||
            !clawt_model_catalog_find_provider(entry->provider)->agent) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "fallback %s: '%s' is not a provider an agent can "
                        "run on", label, entry->provider);
            return FALSE;
        }

        if (entry->account != NULL) {
            account = clawt_config_get_account(self, entry->account);
            if (account == NULL) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "fallback %s: there is no account '%s' in "
                            "accounts:", label, entry->account);
                return FALSE;
            }
            if (!clawt_account_check(account, entry->provider, &why)) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "fallback %s: %s", label, why->message);
                return FALSE;
            }
        }

        candidate = lc_failover_entry_new(
            entry->provider, entry->model,
            account != NULL ? account->config_dir : NULL,
            account != NULL && account->pay_per_use);

        if (!lc_failover_add_fallback(failover, candidate, &why)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "fallback %s: %s", label, why->message);
            return FALSE;
        }
    }

    return TRUE;
}

GPtrArray *
clawt_agent_config_get_mounts(ClawtAgentConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    {
        const gchar *path = "computer.mounts";
        YamlNode *node = agent_node_for_key(self, path, &path);

        return mounts_from_node(node, path);
    }
}

GPtrArray *
clawt_config_get_default_mounts(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    return mounts_from_node(self->root, "defaults.mounts");
}

static GHashTable *
mapping_to_hash(YamlNode *node)
{
    GHashTable *out = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, g_free);
    YamlMapping *mapping;
    GList *members;
    GList *l;

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return out;

    mapping = yaml_node_get_mapping(node);
    members = yaml_mapping_get_members(mapping);

    for (l = members; l != NULL; l = l->next) {
        const gchar *key = l->data;
        const gchar *value = member_string(mapping, key);

        if (value != NULL)
            g_hash_table_insert(out, g_strdup(key), g_strdup(value));
    }

    g_list_free(members);
    return out;
}

GHashTable *
clawt_agent_config_get_env(ClawtAgentConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return mapping_to_hash(node_at_path(self->node, "env", FALSE));
}

void
clawt_room_spec_free(ClawtRoomSpec *self)
{
    if (self == NULL)
        return;

    g_free(self->id);
    g_free(self->name);
    g_free(self->team);
    g_strfreev(self->members);
    g_free(self);
}

/* ── teams ───────────────────────────────────────────────────────── */

void
clawt_team_spec_free(ClawtTeamSpec *self)
{
    if (self == NULL)
        return;

    g_free(self->id);
    g_free(self->name);
    g_free(self->description);
    g_free(self->color);
    g_free(self->broker_server);
    g_strfreev(self->tags);
    g_free(self);
}

/*
 * Lowest order first, ties keeping the order the file has them in.
 *
 * Stable for the same reason the agent list is: teams nobody has ordered
 * all sit at the default, and a fleet that reshuffled its own sidebar on
 * every listing would be worse than one with no ordering at all.
 */
static gint
compare_teams(gconstpointer a, gconstpointer b)
{
    const ClawtTeamSpec *first = *(ClawtTeamSpec *const *)a;
    const ClawtTeamSpec *second = *(ClawtTeamSpec *const *)b;

    if (first->order == second->order)
        return 0;

    return first->order < second->order ? -1 : 1;
}

void
clawt_account_spec_free(ClawtAccountSpec *self)
{
    if (self == NULL)
        return;

    g_free(self->id);
    g_free(self->provider);
    g_free(self->config_dir);
    g_free(self->description);
    g_free(self);
}

void
clawt_vault_entry_free(ClawtVaultEntry *self)
{
    if (self == NULL)
        return;

    g_free(self->name);
    g_free(self->description);
    g_clear_pointer(&self->secret, clawt_secret_ref_free);
    g_strfreev(self->sites);
    g_free(self);
}

/* The strings of a YAML sequence member, or NULL when it is not one. */
static GStrv
member_string_list(YamlMapping *mapping, const gchar *key)
{
    YamlNode *node = yaml_mapping_get_member(mapping, key);
    YamlSequence *sequence;
    GPtrArray *out;
    guint i;

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
        return NULL;

    sequence = yaml_node_get_sequence(node);
    out = g_ptr_array_new();
    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        const gchar *text;

        if (element == NULL || yaml_node_get_node_type(element) != YAML_NODE_SCALAR)
            continue;
        text = yaml_node_get_string(element);
        if (text != NULL && *text != '\0')
            g_ptr_array_add(out, g_ascii_strdown(text, -1));
    }
    g_ptr_array_add(out, NULL);
    return (GStrv)g_ptr_array_free(out, FALSE);
}

GPtrArray *
clawt_config_get_vault(ClawtConfig *self)
{
    GPtrArray *out;
    YamlNode *list;
    YamlSequence *sequence;
    ClawtSecretBackend default_backend;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    out = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_vault_entry_free);
    list = node_at_path(self->root, "vault", FALSE);
    if (list == NULL || yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
        return out;

    default_backend = (ClawtSecretBackend)clawt_config_get_enum(self, "secrets.default_backend");
    sequence = yaml_node_get_sequence(list);
    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        YamlMapping *mapping;
        YamlNode *secret;
        const gchar *name;
        const gchar *kind;
        gint parsed = CLAWT_VAULT_PASSWORD;
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtVaultEntry) entry = NULL;

        if (element == NULL || yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;
        mapping = yaml_node_get_mapping(element);
        name = member_string(mapping, "name");
        kind = member_string(mapping, "kind");
        secret = yaml_mapping_get_member(mapping, "secret");

        /*
         * Skipped, never half-used.  An entry with no sites would be a
         * password any page could ask for, and one whose kind does not
         * parse would type a TOTP seed into a password box -- the
         * secret itself, where only a code was meant to go.
         */
        if (name == NULL || *name == '\0' || secret == NULL) {
            g_warning("vault[%u]: name and secret are both required, so this "
                      "entry is ignored", i);
            continue;
        }
        if (kind != NULL && !clawt_enum_from_nick(CLAWT_TYPE_VAULT_KIND, kind, &parsed)) {
            g_warning("vault '%s': kind '%s' is neither password nor totp, so this "
                      "entry is ignored", name, kind);
            continue;
        }

        entry = g_new0(ClawtVaultEntry, 1);
        entry->name = g_strdup(name);
        entry->description = g_strdup(member_string(mapping, "description"));
        entry->kind = (ClawtVaultKind)parsed;
        entry->sites = member_string_list(mapping, "sites");
        if (entry->sites == NULL || entry->sites[0] == NULL) {
            g_warning("vault '%s': no sites, so it could be typed into any page; "
                      "this entry is ignored until it names its sites", name);
            continue;
        }
        entry->secret = clawt_secret_ref_parse(secret, default_backend, &error);
        if (entry->secret == NULL) {
            /* The reference is named by its key, never by what it holds. */
            g_warning("vault '%s': secret: %s", name,
                      error != NULL ? error->message : "not a secret reference");
            continue;
        }
        g_ptr_array_add(out, g_steal_pointer(&entry));
    }

    return out;
}

ClawtVaultEntry *
clawt_config_get_vault_entry(ClawtConfig *self, const gchar *name)
{
    g_autoptr(GPtrArray) entries = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    if (name == NULL || *name == '\0')
        return NULL;
    entries = clawt_config_get_vault(self);
    for (i = 0; i < entries->len; i++) {
        ClawtVaultEntry *entry = g_ptr_array_index(entries, i);

        if (g_strcmp0(entry->name, name) == 0)
            return g_ptr_array_steal_index(entries, i);
    }
    return NULL;
}

gboolean
clawt_vault_entry_allows_host(ClawtVaultEntry *self, const gchar *host)
{
    g_autofree gchar *lower = NULL;
    gsize length;
    guint i;

    g_return_val_if_fail(self != NULL, FALSE);

    if (host == NULL || *host == '\0' || self->sites == NULL)
        return FALSE;

    lower = g_ascii_strdown(host, -1);
    length = strlen(lower);
    for (i = 0; self->sites[i] != NULL; i++) {
        const gchar *site = self->sites[i];
        gsize site_length = strlen(site);

        if (g_strcmp0(lower, site) == 0)
            return TRUE;

        /* A subdomain: "login.example.com" under "example.com", never
         * "evilexample.com" -- the character before must be a dot. */
        if (length > site_length && g_str_has_suffix(lower, site) &&
            lower[length - site_length - 1] == '.')
            return TRUE;
    }
    return FALSE;
}

/* ~ and ~/ expanded; anything else as written. */
static gchar *
expand_home(const gchar *path)
{
    if (path == NULL)
        return NULL;
    if (g_strcmp0(path, "~") == 0)
        return g_strdup(g_get_home_dir());
    if (g_str_has_prefix(path, "~/"))
        return g_build_filename(g_get_home_dir(), path + 2, NULL);
    return g_strdup(path);
}

GPtrArray *
clawt_config_get_accounts(ClawtConfig *self)
{
    GPtrArray *out;
    YamlNode *accounts;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    out = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_account_spec_free);

    accounts = node_at_path(self->root, "accounts", FALSE);
    if (accounts == NULL || yaml_node_get_node_type(accounts) != YAML_NODE_SEQUENCE)
        return out;

    sequence = yaml_node_get_sequence(accounts);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *entry = yaml_sequence_get_element(sequence, i);
        YamlMapping *mapping;
        ClawtAccountSpec *spec;

        if (entry == NULL || yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
            continue;
        mapping = yaml_node_get_mapping(entry);

        /*
         * Skipped rather than half-used: an account without a directory
         * would be the default login under another name.
         *
         * All three null is the generated example's placeholder
         * (`id: null`), not an account somebody wrote. Warning there
         * aborts `make test`: g_test treats g_warning as fatal, and
         * /schema/example-config-loads reads that file. A partial
         * account still warns.
         */
        {
            const gchar *account_id = member_string(mapping, "id");
            const gchar *provider = member_string(mapping, "provider");
            const gchar *config_dir = member_string(mapping, "config_dir");

            if (account_id == NULL && provider == NULL &&
                config_dir == NULL)
                continue;

            if (account_id == NULL || provider == NULL ||
                config_dir == NULL) {
                g_warning("accounts[%u]: id, provider and config_dir are "
                          "all required, so this account is ignored", i);
                continue;
            }

            spec = g_new0(ClawtAccountSpec, 1);
            spec->id = g_strdup(account_id);
            spec->provider = g_strdup(provider);
            spec->config_dir = expand_home(config_dir);
        }
        spec->description = g_strdup(member_string(mapping, "description"));
        {
            YamlNode *flag = yaml_mapping_get_member(mapping, "pay_per_use");

            spec->pay_per_use =
                flag != NULL &&
                yaml_node_get_node_type(flag) == YAML_NODE_SCALAR &&
                node_to_boolean(flag);
        }
        g_ptr_array_add(out, spec);
    }

    return out;
}

ClawtAccountSpec *
clawt_config_get_account(ClawtConfig *self, const gchar *account_id)
{
    g_autoptr(GPtrArray) accounts = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    if (account_id == NULL || *account_id == '\0')
        return NULL;

    accounts = clawt_config_get_accounts(self);
    for (i = 0; i < accounts->len; i++) {
        ClawtAccountSpec *spec = g_ptr_array_index(accounts, i);

        if (g_strcmp0(spec->id, account_id) == 0)
            return g_ptr_array_steal_index(accounts, i);
    }

    return NULL;
}

gboolean
clawt_config_add_account(ClawtConfig  *self,
                         const gchar  *account_id,
                         const gchar  *provider,
                         const gchar  *config_dir,
                         const gchar  *description,
                         GError      **error)
{
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(ClawtAccountSpec) existing = NULL;
    ClawtAccountSpec candidate = { NULL, NULL, NULL, NULL, FALSE };
    YamlMapping *mapping;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    if (!clawt_is_valid_id(account_id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a usable account id: ids may hold only "
                    "lowercase letters, digits, '-' and '_', and must not "
                    "start with punctuation",
                    account_id != NULL ? account_id : "");
        return FALSE;
    }
    if (provider == NULL || *provider == '\0' || config_dir == NULL || *config_dir == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "an account needs a provider and a directory");
        return FALSE;
    }

    existing = clawt_config_get_account(self, account_id);
    if (existing != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "an account called '%s' already exists", account_id);
        return FALSE;
    }

    /* Refused here rather than saved and then refused by every agent. */
    candidate.id = (gchar *)account_id;
    candidate.provider = (gchar *)provider;
    candidate.config_dir = (gchar *)config_dir;
    if (!clawt_account_check(&candidate, provider, error))
        return FALSE;

    entry = yaml_node_new_mapping(NULL);
    mapping = yaml_node_get_mapping(entry);
    {
        g_autoptr(YamlNode) id_node = yaml_node_new_string(account_id);
        g_autoptr(YamlNode) provider_node = yaml_node_new_string(provider);
        g_autoptr(YamlNode) dir_node = yaml_node_new_string(config_dir);

        yaml_mapping_set_member(mapping, "id", id_node);
        yaml_mapping_set_member(mapping, "provider", provider_node);
        yaml_mapping_set_member(mapping, "config_dir", dir_node);
    }
    if (description != NULL && *description != '\0') {
        g_autoptr(YamlNode) description_node = yaml_node_new_string(description);

        yaml_mapping_set_member(mapping, "description", description_node);
    }

    if (!clawt_config_list_add(self->root, "accounts", entry, error))
        return FALSE;
    return TRUE;
}

gboolean
clawt_config_remove_account(ClawtConfig *self, const gchar *account_id)
{
    YamlNode *accounts_node;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(account_id != NULL, FALSE);

    accounts_node = node_at_path(self->root, "accounts", FALSE);
    if (accounts_node == NULL ||
        yaml_node_get_node_type(accounts_node) != YAML_NODE_SEQUENCE)
        return FALSE;

    sequence = yaml_node_get_sequence(accounts_node);
    length = yaml_sequence_get_length(sequence);
    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;
        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "id"), account_id) == 0) {
            yaml_sequence_remove_element(sequence, i);
            return TRUE;
        }
    }

    return FALSE;
}

gboolean
clawt_account_check(const ClawtAccountSpec *account,
                    const gchar            *agent_provider,
                    GError                **error)
{
    const gchar *account_cli;
    const gchar *agent_cli;
    g_autoptr(AiCliClient) probe = NULL;

    g_return_val_if_fail(account != NULL, FALSE);

    /*
     * Compared after libreclaw's normalisation, because that is what
     * decides which CLI actually runs: "claude" and "claude-code" are one
     * login, and an unknown name runs Claude Code.
     */
    account_cli = lc_provider_type_normalize(account->provider, account->id);
    agent_cli = lc_provider_type_normalize(agent_provider, "agent");

    /* A provider libreclaw does not run has no login to point anywhere. */
    if ((account->provider != NULL && account_cli == NULL) ||
        (agent_provider != NULL && agent_cli == NULL)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "account '%s': provider '%s' is not one libreclaw runs "
                    "(valid: %s)", account->id,
                    account_cli == NULL ? account->provider : agent_provider,
                    lc_provider_type_valid_list());
        return FALSE;
    }

    if (g_strcmp0(account_cli, agent_cli) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "account '%s' is a %s login and this agent runs %s",
                    account->id, account_cli, agent_cli);
        return FALSE;
    }

    /*
     * Relative, it would be looked for in the workspace, by whatever the
     * agent put there; libreclaw refuses every turn on one (VENTURE #1030).
     */
    {
        g_autofree gchar *dir = expand_home(account->config_dir);

        if (dir != NULL && !g_path_is_absolute(dir)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "account '%s': config_dir '%s' is not a whole path; "
                        "write it from / or with ~/", account->id,
                        account->config_dir);
            return FALSE;
        }
    }

    /* Asked of the client, so a CLI gaining the ability needs no edit here. */
    probe = lc_client_factory_new(account_cli, NULL, NULL, NULL, FALSE);
    if (probe == NULL || !ai_cli_client_supports_config_dir(probe)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "account '%s': %s keeps its login under $HOME and cannot "
                    "be pointed at another one", account->id, account_cli);
        return FALSE;
    }

    return TRUE;
}

GPtrArray *
clawt_config_get_teams(ClawtConfig *self)
{
    GPtrArray *out;
    YamlNode *teams;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    out = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_team_spec_free);

    teams = node_at_path(self->root, "teams", FALSE);
    if (teams == NULL || yaml_node_get_node_type(teams) != YAML_NODE_SEQUENCE)
        return out;

    sequence = yaml_node_get_sequence(teams);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *entry = yaml_sequence_get_element(sequence, i);
        ClawtTeamSpec *spec;
        const gchar *id;

        if (entry == NULL ||
            yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
            continue;

        id = member_string(yaml_node_get_mapping(entry), "id");

        if (id == NULL) {
            /*
             * A team with no id cannot be joined or addressed, so it is
             * skipped with a warning rather than given a generated one.
             */
            g_warning("teams[%u]: no id, so this team is ignored", i);
            continue;
        }

        spec = g_new0(ClawtTeamSpec, 1);
        spec->id = g_strdup(id);
        spec->name = g_strdup(member_string(yaml_node_get_mapping(entry),
                                            "name"));
        spec->description =
            g_strdup(member_string(yaml_node_get_mapping(entry),
                                   "description"));
        spec->color = g_strdup(member_string(yaml_node_get_mapping(entry),
                                             "color"));
        spec->broker_server =
            g_strdup(member_string(yaml_node_get_mapping(entry),
                                   "broker_server"));
        spec->tags = node_to_strv(
            yaml_mapping_get_member(yaml_node_get_mapping(entry), "tags"));

        {
            YamlNode *node = node_at_path(entry, "order", FALSE);

            spec->order = (node != NULL) ? (gint)yaml_node_get_int(node) : 0;
        }

        g_ptr_array_add(out, spec);
    }

    g_ptr_array_sort(out, compare_teams);

    return out;
}

ClawtTeamSpec *
clawt_config_get_team(ClawtConfig *self, const gchar *team_id)
{
    g_autoptr(GPtrArray) teams = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    if (team_id == NULL || *team_id == '\0')
        return NULL;

    teams = clawt_config_get_teams(self);

    for (i = 0; i < teams->len; i++) {
        ClawtTeamSpec *spec = g_ptr_array_index(teams, i);

        if (g_strcmp0(spec->id, team_id) == 0) {
            /* Stolen out of the array rather than copied. */
            g_ptr_array_set_free_func(teams, NULL);
            g_ptr_array_remove_index(teams, i);
            g_ptr_array_set_free_func(
                teams, (GDestroyNotify)clawt_team_spec_free);
            return spec;
        }
    }

    return NULL;
}

gboolean
clawt_config_add_team(ClawtConfig *self, const gchar *team_id, GError **error)
{
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(YamlNode) id_node = NULL;
    g_autoptr(ClawtTeamSpec) existing = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    if (!clawt_is_valid_id(team_id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a usable team id: ids may hold only "
                    "lowercase letters, digits, '-' and '_', and must not "
                    "start with punctuation",
                    team_id != NULL ? team_id : "");
        return FALSE;
    }

    existing = clawt_config_get_team(self, team_id);

    if (existing != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "a team called '%s' already exists", team_id);
        return FALSE;
    }

    entry = yaml_node_new_mapping(NULL);
    id_node = yaml_node_new_string(team_id);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), "id", id_node);

    if (!clawt_config_list_add(self->root, "teams", entry, error))
        return FALSE;

    return TRUE;
}

/* The team's own mapping node, or NULL. */
static YamlNode *
team_node(ClawtConfig *self, const gchar *team_id)
{
    YamlNode *teams_node = node_at_path(self->root, "teams", FALSE);
    YamlSequence *sequence;
    guint i;
    guint length;

    if (teams_node == NULL ||
        yaml_node_get_node_type(teams_node) != YAML_NODE_SEQUENCE)
        return NULL;

    sequence = yaml_node_get_sequence(teams_node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "id"),
                      team_id) == 0)
            return element;
    }

    return NULL;
}

gboolean
clawt_config_set_team_string(ClawtConfig *self,
                             const gchar *team_id,
                             const gchar *key,
                             const gchar *value)
{
    YamlNode *entry;
    g_autoptr(YamlNode) node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    entry = team_node(self, team_id);

    if (entry == NULL)
        return FALSE;

    /*
     * The id is what everything else refers to the team by, so changing
     * it here would leave every agent naming a team that no longer
     * exists. Renaming is a create, a move and a remove, and it is not
     * this function's to do silently.
     */
    if (g_strcmp0(key, "id") == 0)
        return FALSE;

    /*
     * A dotted key is a path inside the team, as everywhere else in the
     * file: `computer.container.cpus` is three levels, not one member
     * with dots in its name, which nothing would ever read back.
     */
    if (strchr(key, '.') != NULL) {
        g_autofree gchar *parent_path = g_strdup(key);
        gchar *last_dot = strrchr(parent_path, '.');
        const gchar *leaf = last_dot + 1;
        YamlNode *parent;

        *last_dot = '\0';

        if (value == NULL || *value == '\0') {
            parent = node_at_path(entry, parent_path, FALSE);

            if (parent != NULL &&
                yaml_node_get_node_type(parent) == YAML_NODE_MAPPING)
                yaml_mapping_remove_member(yaml_node_get_mapping(parent),
                                           leaf);
            return TRUE;
        }

        parent = node_at_path(entry, parent_path, TRUE);

        if (parent == NULL ||
            yaml_node_get_node_type(parent) != YAML_NODE_MAPPING)
            return FALSE;

        node = yaml_node_new_string(value);
        yaml_mapping_set_member(yaml_node_get_mapping(parent), leaf, node);
        return TRUE;
    }

    if (value == NULL || *value == '\0') {
        yaml_mapping_remove_member(yaml_node_get_mapping(entry), key);
        return TRUE;
    }

    node = yaml_node_new_string(value);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), key, node);

    {
        g_autofree gchar *schema_key = g_strdup_printf("teams.%s", key);

        apply_schema_comment(
            yaml_mapping_get_member(yaml_node_get_mapping(entry), key),
            schema_key);
    }

    return TRUE;
}

/* ── Container limits, at three levels ───────────────────────────── */

const gchar *
clawt_setting_source_nick(ClawtSettingSource source)
{
    switch (source) {
    case CLAWT_SETTING_FROM_NONE:     return "";
    case CLAWT_SETTING_FROM_AGENT:    return "agent";
    case CLAWT_SETTING_FROM_TEAM:     return "team";
    case CLAWT_SETTING_FROM_DEFAULTS: return "defaults";
    }

    return "";
}

gchar *
clawt_container_limit_fleet_key(const gchar *key)
{
    g_return_val_if_fail(key != NULL, NULL);

    if (g_str_has_prefix(key, "computer.container."))
        return g_strconcat("defaults.container.",
                           key + strlen("computer.container."), NULL);

    return g_strconcat("defaults.", key, NULL);
}

/* Blank is unset at every level, as it is for the setters. */
static const gchar *
limit_value_or_null(const gchar *value)
{
    if (value == NULL)
        return NULL;

    while (g_ascii_isspace(*value))
        value++;

    return (*value != '\0') ? value : NULL;
}

const gchar *
clawt_config_get_team_container_limit(ClawtConfig *self,
                                      const gchar *team_id,
                                      const gchar *key)
{
    YamlNode *entry;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    g_return_val_if_fail(key != NULL, NULL);

    if (team_id == NULL || *team_id == '\0')
        return NULL;

    entry = team_node(self, team_id);

    return (entry != NULL) ? limit_value_or_null(lookup_string(entry, key))
                           : NULL;
}

const gchar *
clawt_agent_config_get_container_limit(ClawtAgentConfig    *self,
                                       const gchar         *key,
                                       ClawtSettingSource  *source,
                                       const gchar        **team_id)
{
    const gchar *value;
    const gchar *team;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    if (source != NULL)
        *source = CLAWT_SETTING_FROM_NONE;

    if (team_id != NULL)
        *team_id = NULL;

    /* The agent's own -- or its shared machine's, by the usual redirect. */
    {
        const gchar *path = key;
        YamlNode *node = agent_node_for_key(self, key, &path);

        value = limit_value_or_null(lookup_string(node, path));

        if (value != NULL) {
            if (source != NULL)
                *source = CLAWT_SETTING_FROM_AGENT;
            return value;
        }
    }

    if (AGENT_OWNER(self) == NULL)
        return NULL;

    /* Its team's. */
    team = lookup_string(self->node, "team");
    value = clawt_config_get_team_container_limit(AGENT_OWNER(self), team, key);

    if (value != NULL) {
        if (source != NULL)
            *source = CLAWT_SETTING_FROM_TEAM;
        if (team_id != NULL)
            *team_id = team;
        return value;
    }

    /* The fleet's. */
    {
        g_autofree gchar *fleet_key = clawt_container_limit_fleet_key(key);

        value = limit_value_or_null(lookup_string(AGENT_OWNER(self)->root,
                                                  fleet_key));
    }

    if (value != NULL && source != NULL)
        *source = CLAWT_SETTING_FROM_DEFAULTS;

    return value;
}

gboolean
clawt_config_set_team_string_list(ClawtConfig        *self,
                                  const gchar        *team_id,
                                  const gchar        *key,
                                  const gchar *const *values)
{
    YamlNode *entry;
    g_autoptr(YamlNode) node = NULL;
    gsize i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    entry = team_node(self, team_id);

    if (entry == NULL)
        return FALSE;

    if (values == NULL || values[0] == NULL) {
        yaml_mapping_remove_member(yaml_node_get_mapping(entry), key);
        return TRUE;
    }

    node = yaml_node_new_sequence(NULL);

    for (i = 0; values[i] != NULL; i++)
        yaml_sequence_add_string_element(yaml_node_get_sequence(node),
                                         values[i]);

    yaml_mapping_set_member(yaml_node_get_mapping(entry), key, node);

    {
        g_autofree gchar *schema_key = g_strdup_printf("teams.%s", key);

        apply_schema_comment(
            yaml_mapping_get_member(yaml_node_get_mapping(entry), key),
            schema_key);
    }

    return TRUE;
}

GStrv
clawt_config_get_team_string_list(ClawtConfig *self,
                                  const gchar *team_id,
                                  const gchar *key)
{
    YamlNode *entry;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    g_return_val_if_fail(key != NULL, NULL);

    entry = team_node(self, team_id);

    if (entry == NULL)
        return NULL;

    return node_to_strv(
        yaml_mapping_get_member(yaml_node_get_mapping(entry), key));
}

gboolean
clawt_config_remove_team(ClawtConfig *self, const gchar *team_id)
{
    YamlNode *teams_node;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(team_id != NULL, FALSE);

    teams_node = node_at_path(self->root, "teams", FALSE);
    if (teams_node == NULL ||
        yaml_node_get_node_type(teams_node) != YAML_NODE_SEQUENCE)
        return FALSE;

    sequence = yaml_node_get_sequence(teams_node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "id"),
                      team_id) == 0) {
            yaml_sequence_remove_element(sequence, i);
            return TRUE;
        }
    }

    return FALSE;
}

/*
 * Why @member cannot be a room member, or %NULL when it can.
 *
 * One predicate for the two places that care: clawt_config_get_rooms()
 * drops the member so nothing ever matches against it, and
 * warn_about_rooms() reports it once per load.  Two copies would be two
 * answers to one question, and the reporting copy is the one nobody
 * would notice had drifted.
 *
 * A comma gets its own sentence because it is the mistake people
 * actually make, and because the generic message is unhelpful for it:
 * being told that `alice,bob,oryx-research` may not contain a comma
 * does not suggest writing three list entries.  It is not *split* here
 * -- node_to_strv() deliberately does not split a scalar on commas, so
 * that a path may contain one, and guessing at the intent in this one
 * key would be the same mistake in the other direction.
 */
static const gchar *
room_member_refusal(const gchar *member)
{
    if (member == NULL || *member == '\0')
        return "an empty member id names nobody";

    if (strchr(member, ',') != NULL)
        return "this looks like a comma-separated list written as one "
               "value; `members:` takes a YAML list, one id per entry";

    if (!clawt_is_valid_id(member))
        return "member ids may hold only lowercase letters, digits, '-' "
               "and '_', and must not start with punctuation";

    return NULL;
}

/*
 * The members of one room, with anything unusable left out.
 *
 * Dropped rather than kept, because a member id no agent can ever have
 * is matched against on every message into that room for the life of
 * the fleet, and never matches.  What the author lost is reported by
 * warn_about_rooms(); what is left here is a list every entry of which
 * could name somebody.
 */
static GStrv
room_members_from_node(YamlNode *node)
{
    g_auto(GStrv) raw = node_to_strv(node);
    GPtrArray *out;
    gsize i;

    if (raw == NULL)
        return NULL;

    out = g_ptr_array_new_with_free_func(g_free);

    for (i = 0; raw[i] != NULL; i++) {
        if (room_member_refusal(raw[i]) != NULL)
            continue;

        g_ptr_array_add(out, g_strdup(raw[i]));
    }

    g_ptr_array_add(out, NULL);
    return (GStrv)g_ptr_array_free(out, FALSE);
}

void
clawt_cost_tag_rule_free(ClawtCostTagRule *self)
{
    if (self == NULL)
        return;

    g_free(self->origin);
    g_strfreev(self->tags);
    g_free(self);
}

GPtrArray *
clawt_config_get_cost_tag_rules(ClawtConfig *self)
{
    GPtrArray *out;
    YamlNode *rules;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    out = g_ptr_array_new_with_free_func(
              (GDestroyNotify)clawt_cost_tag_rule_free);

    rules = node_at_path(self->root, "cost.tag_rules", FALSE);
    if (rules == NULL || yaml_node_get_node_type(rules) != YAML_NODE_SEQUENCE)
        return out;

    sequence = yaml_node_get_sequence(rules);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *entry = yaml_sequence_get_element(sequence, i);
        ClawtCostTagRule *rule;
        const gchar *origin;

        if (entry == NULL ||
            yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
            continue;

        origin = member_string(yaml_node_get_mapping(entry), "origin");
        if (origin == NULL)
            continue;

        rule = g_new0(ClawtCostTagRule, 1);
        rule->origin = g_strdup(origin);
        rule->tags = node_to_strv(node_at_path(entry, "tags", FALSE));
        g_ptr_array_add(out, rule);
    }

    return out;
}

gboolean
clawt_config_check_cost_tags(ClawtConfig        *self,
                             const gchar *const *tags,
                             GError            **error)
{
    g_auto(GStrv) known = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    known = clawt_config_get_string_list(self, "cost.tags");

    for (i = 0; tags != NULL && tags[i] != NULL; i++) {
        g_autofree gchar *list = NULL;

        if (known != NULL &&
            g_strv_contains((const gchar *const *)known, tags[i]))
            continue;

        list = (known != NULL) ? g_strjoinv(", ", known) : g_strdup("none");
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "unknown tag '%s'; cost.tags has: %s", tags[i], list);
        return FALSE;
    }

    return TRUE;
}

static gboolean
is_tag_name(const gchar *name)
{
    const gchar *p;

    if (name == NULL || *name == '\0')
        return FALSE;

    for (p = name; *p != '\0'; p++) {
        if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) &&
            *p != '-' && *p != '_')
            return FALSE;
    }

    return TRUE;
}

static gboolean
validate_cost_tags(ClawtConfig *self, GError **error)
{
    g_auto(GStrv) known = clawt_config_get_string_list(self, "cost.tags");
    g_autoptr(GPtrArray) rules = clawt_config_get_cost_tag_rules(self);
    guint i;

    for (i = 0; known != NULL && known[i] != NULL; i++) {
        if (!is_tag_name(known[i]) ||
            g_strcmp0(known[i], CLAWT_USAGE_UNTAGGED) == 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "cost.tags: '%s' is not a tag name; a tag is "
                        "lower-case letters, digits, '-' and '_', and not "
                        "'%s'", known[i], CLAWT_USAGE_UNTAGGED);
            return FALSE;
        }
    }

    for (i = 0; i < rules->len; i++) {
        ClawtCostTagRule *rule = g_ptr_array_index(rules, i);
        g_autoptr(GError) local = NULL;

        if (!clawt_config_check_cost_tags(
                self, (const gchar *const *)rule->tags, &local)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "cost.tag_rules[%u] (%s): %s", i, rule->origin,
                        local->message);
            return FALSE;
        }
    }

    return TRUE;
}

GPtrArray *
clawt_config_get_rooms(ClawtConfig *self)
{
    GPtrArray *out;
    YamlNode *rooms;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    out = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_room_spec_free);

    rooms = node_at_path(self->root, "rooms", FALSE);
    if (rooms == NULL || yaml_node_get_node_type(rooms) != YAML_NODE_SEQUENCE)
        return out;

    sequence = yaml_node_get_sequence(rooms);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *entry = yaml_sequence_get_element(sequence, i);
        ClawtRoomSpec *spec;
        const gchar *id;

        if (entry == NULL ||
            yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
            continue;

        id = member_string(yaml_node_get_mapping(entry), "id");
        if (id == NULL) {
            /*
             * A room with no id cannot be referred to or joined, so it is
             * skipped with a warning rather than given a generated one --
             * a room nobody can name is not what the author meant.
             */
            g_warning("rooms[%u]: no id, so this room is ignored", i);
            continue;
        }

        spec = g_new0(ClawtRoomSpec, 1);
        spec->id = g_strdup(id);
        spec->name = g_strdup(member_string(yaml_node_get_mapping(entry),
                                            "name"));
        spec->members = room_members_from_node(
                            node_at_path(entry, "members", FALSE));

        {
            YamlNode *node = node_at_path(entry, "require_mention", FALSE);

            /*
             * Whether the room said anything is carried separately.
             *
             * The schema default is `false`, which is right for a room
             * with two members and wrong for a standup: without a
             * mention rule every member takes a turn on every remark,
             * which is expensive and is never what anybody wanted.  So
             * a room that declares nothing lets #ClawtRoom answer from
             * its member count, and this flag is how it knows nobody
             * chose.
             */
            spec->require_mention_set = (node != NULL);
            spec->require_mention = (node != NULL)
                ? node_to_boolean(node)
                : g_strcmp0(schema_default_for("rooms.require_mention"),
                            "true") == 0;
        }

        {
            YamlNode *node = node_at_path(entry, "max_hops", FALSE);

            spec->max_hops = (node != NULL)
                ? (guint)yaml_node_get_int(node) : 0;
        }

        {
            YamlNode *node = node_at_path(entry, "max_chain", FALSE);
            const gchar *fallback = schema_default_for("rooms.max_chain");
            gint64 chain;

            /*
             * The schema default when the room says nothing, as
             * catchup_messages below resolves: 0 here means "no cap",
             * which is the opposite of what a room that declared
             * nothing should get.  A negative number is read as 0
             * rather than wrapped to four billion.
             */
            chain = (node != NULL)
                ? yaml_node_get_int(node)
                : g_ascii_strtoll(fallback != NULL ? fallback : "0",
                                  NULL, 10);
            spec->max_chain = (guint)MAX(chain, 0);
        }

        {
            YamlNode *node = node_at_path(entry, "order", FALSE);

            spec->order = (node != NULL) ? (gint)yaml_node_get_int(node) : 0;
        }

        spec->team = g_strdup(member_string(yaml_node_get_mapping(entry),
                                            "team"));

        {
            YamlNode *node = node_at_path(entry, "catchup_messages", FALSE);
            const gchar *fallback =
                schema_default_for("rooms.catchup_messages");

            /*
             * Through the schema default rather than a literal, for the
             * reason require_mention above resolves that way: a room
             * that declares nothing must behave as the documented
             * default rather than as zero, which here would silently
             * turn the catch-up off for every room in the fleet.
             */
            spec->catchup_messages = (node != NULL)
                ? (guint)yaml_node_get_int(node)
                : (guint)g_ascii_strtoull(fallback != NULL ? fallback : "0",
                                          NULL, 10);
        }

        {
            YamlNode *node = node_at_path(entry, "turn_timeout_seconds",
                                          FALSE);
            gint64 seconds;

            /*
             * The schema default when the room says nothing, the same way
             * require_mention above resolves -- a room that declares
             * nothing must behave as the documented default rather than
             * as its opposite, and 0 here means "no bound at all".
             */
            if (node != NULL) {
                seconds = yaml_node_get_int(node);
            } else {
                const gchar *fallback =
                    schema_default_for("rooms.turn_timeout_seconds");

                seconds = (fallback != NULL)
                    ? g_ascii_strtoll(fallback, NULL, 10) : 0;
            }

            /*
             * Floored rather than refused.  A minute is the shortest turn
             * worth bounding -- below it an agent that pauses to think is
             * indistinguishable from one that has stopped -- and a config
             * this daemon refuses to load is a worse answer than one it
             * corrects and says so.
             */
            if (seconds > 0 && seconds < 60) {
                g_warning("rooms[%u]: turn_timeout_seconds of %" G_GINT64_FORMAT
                          " is below the floor of 60; using 60", i, seconds);
                seconds = 60;
            }

            spec->turn_timeout_seconds =
                (seconds > 0) ? (guint)seconds : 0;
        }

        g_ptr_array_add(out, spec);
    }

    return out;
}

GHashTable *
clawt_secret_refs_resolve_credentials(GHashTable   *credentials,
                                      const gchar  *secrets_dir,
                                      guint         timeout_seconds,
                                      GError      **error)
{
    GHashTable *out;
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    g_return_val_if_fail(credentials != NULL, NULL);

    out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

    g_hash_table_iter_init(&iter, credentials);

    while (g_hash_table_iter_next(&iter, &key, &value)) {
        g_autofree gchar *resolved = NULL;
        g_autoptr(GError) local = NULL;

        resolved = clawt_secret_ref_resolve(value, secrets_dir,
                                            timeout_seconds, &local);

        if (resolved == NULL) {
            g_autofree gchar *described = clawt_secret_ref_describe(value);

            /*
             * Named by reference, never by value -- this message reaches
             * logs and IPC replies.
             */
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                        "credentials.%s: could not resolve %s: %s",
                        (const gchar *)key, described,
                        local != NULL ? local->message : "unknown reason");
            g_hash_table_unref(out);
            return NULL;
        }

        g_hash_table_insert(out, g_ascii_strup((const gchar *)key, -1),
                            g_steal_pointer(&resolved));
    }

    return out;
}

GHashTable *
clawt_agent_config_broker_names(ClawtAgentConfig *self)
{
    g_autoptr(GHashTable) env = NULL;
    g_autoptr(GHashTable) credentials = NULL;
    GHashTable *out;
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    g_return_val_if_fail(self != NULL, NULL);

    out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    env = clawt_agent_config_get_env(self);
    credentials = clawt_agent_config_get_credentials(self);

    if (env != NULL) {
        g_hash_table_iter_init(&iter, env);

        while (g_hash_table_iter_next(&iter, &key, &value))
            g_hash_table_insert(out, g_strdup(key),
                                g_str_has_suffix(key, "_BASE_URL")
                                ? g_strdup(value) : g_strdup("x"));
    }

    /* After env:, as the daemon builds the child's environment. */
    if (credentials != NULL) {
        g_hash_table_iter_init(&iter, credentials);

        while (g_hash_table_iter_next(&iter, &key, &value))
            g_hash_table_insert(out, g_ascii_strup(key, -1), g_strdup("x"));
    }

    return out;
}

GHashTable *
clawt_agent_config_resolve_credentials(ClawtAgentConfig  *self,
                                       const gchar       *secrets_dir,
                                       guint              timeout_seconds,
                                       GError           **error)
{
    g_autoptr(GHashTable) credentials = NULL;

    g_return_val_if_fail(self != NULL, NULL);

    credentials = clawt_agent_config_get_credentials(self);

    return clawt_secret_refs_resolve_credentials(credentials, secrets_dir,
                                                 timeout_seconds, error);
}

ClawtSecretRef *
clawt_agent_config_get_secret(ClawtAgentConfig *self, const gchar *key)
{
    YamlNode *node;
    ClawtSecretBackend default_backend;
    g_autoptr(GError) error = NULL;
    ClawtSecretRef *ref;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    node = node_at_path(self->node, key, FALSE);
    if (node == NULL)
        return NULL;

    default_backend = (ClawtSecretBackend)
        clawt_config_get_enum(agent_fleet(self), "secrets.default_backend");

    ref = clawt_secret_ref_parse(node, default_backend, &error);
    if (ref == NULL && error != NULL) {
        /*
         * A malformed reference is a warning, not a hard failure: it
         * disables one credential rather than the agent, and the message
         * says which key so it can be fixed without bisecting the file.
         */
        g_warning("agent %s: %s: %s", self->id, key, error->message);
        return NULL;
    }

    return ref;
}

gchar *
clawt_agent_config_get_raw_yaml(ClawtAgentConfig *self, const gchar *key)
{
    g_autoptr(YamlGenerator) generator = NULL;
    YamlNode *node;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    node = node_at_path(self->node, key, FALSE);
    if (node == NULL)
        return NULL;

    generator = yaml_generator_new();
    yaml_generator_set_root(generator, node);

    return yaml_generator_to_data(generator, NULL, NULL);
}

GHashTable *
clawt_agent_config_get_credentials(ClawtAgentConfig *self)
{
    GHashTable *out;
    YamlNode *node;
    YamlMapping *mapping;
    GList *members;
    GList *l;
    ClawtSecretBackend default_backend;

    g_return_val_if_fail(self != NULL, NULL);

    out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                (GDestroyNotify)clawt_secret_ref_free);

    node = node_at_path(self->node, "credentials", FALSE);
    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return out;

    default_backend = (ClawtSecretBackend)
        clawt_config_get_enum(agent_fleet(self), "secrets.default_backend");

    mapping = yaml_node_get_mapping(node);
    members = yaml_mapping_get_members(mapping);

    for (l = members; l != NULL; l = l->next) {
        const gchar *key = l->data;
        g_autoptr(GError) error = NULL;
        ClawtSecretRef *ref;

        ref = clawt_secret_ref_parse(yaml_mapping_get_member(mapping, key),
                                     default_backend, &error);
        if (ref == NULL) {
            /*
             * A bad reference disables the agent rather than being skipped:
             * an agent silently missing the credential it needs fails later,
             * in a way that looks like the service being down.
             */
            agent_mark_shadow(self, "credential '%s': %s", key,
                              error->message);
            continue;
        }

        g_hash_table_insert(out, g_strdup(key), ref);
    }

    g_list_free(members);
    return out;
}

/* ── ClawtConfig ─────────────────────────────────────────────────── */

static void
clawt_config_finalize(GObject *object)
{
    ClawtConfig *self = CLAWT_CONFIG(object);

    /* Every queued save lands before the config goes. */
    if (self->writer != NULL)
        g_thread_pool_free(self->writer, FALSE, TRUE);

    /* Agent configurations that outlive this one stop reaching it. */
    self->link->config = NULL;
    g_clear_pointer(&self->link, config_link_unref);

    g_clear_pointer(&self->save_context, g_main_context_unref);
    g_clear_pointer(&self->known_hash, g_free);
    g_slist_free_full(g_steal_pointer(&self->captures),
                      (GDestroyNotify)g_ptr_array_unref);
    g_clear_pointer(&self->unapplied, g_ptr_array_unref);
    g_clear_pointer(&self->saved_text, g_free);
    g_clear_pointer(&self->path, g_free);
    g_clear_pointer(&self->file_hash, g_free);
    g_clear_pointer(&self->root, yaml_node_unref);
    g_clear_pointer(&self->agents, g_ptr_array_unref);
    g_clear_pointer(&self->integrations, g_ptr_array_unref);
    g_clear_pointer(&self->routines, g_ptr_array_unref);
    g_clear_pointer(&self->triggers, g_ptr_array_unref);
    g_clear_pointer(&self->warnings, g_ptr_array_unref);
    g_clear_pointer(&self->scratch, yaml_node_unref);
    g_clear_pointer(&self->ephemeral, yaml_node_unref);

    G_OBJECT_CLASS(clawt_config_parent_class)->finalize(object);
}

static void
clawt_config_class_init(ClawtConfigClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = clawt_config_finalize;
}

static void
clawt_config_init(ClawtConfig *self)
{
    self->link = g_new0(ConfigLink, 1);
    self->link->ref_count = 1;
    self->link->config = self;
    self->root = yaml_node_new_mapping(NULL);
    self->agents = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_agent_config_unref);
    self->integrations = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_integration_config_unref);
    self->routines = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_routine_unref);
    self->triggers = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_trigger_unref);
    self->warnings = g_ptr_array_new_with_free_func(g_free);
}

ClawtConfig *
clawt_config_new(void)
{
    return g_object_new(CLAWT_TYPE_CONFIG, NULL);
}

/*
 * Where an agent configuration reads a fleet-wide value: its own config,
 * or -- once that config is gone (a reload replaced it) -- an empty one,
 * so the answer is the schema's default rather than a critical and a 0
 * that happens to be a real member of the enum.  Reads only: nothing is
 * ever written to the empty one.
 */
static ClawtConfig *
agent_fleet(ClawtAgentConfig *self)
{
    static ClawtConfig *defaults = NULL;
    ClawtConfig *owner = AGENT_OWNER(self);

    if (owner != NULL)
        return owner;

    if (g_once_init_enter_pointer(&defaults))
        g_once_init_leave_pointer(&defaults, clawt_config_new());

    return defaults;
}

/*
 * Rebuilds the agent list from the YAML tree.
 *
 * Called after every load and after any structural change, so the list and
 * the tree cannot disagree -- an agent removed from one but not the other
 * would be a bug that only shows up on the next save.
 */
/*
 * A bad egress.allow entry is a warning, not a refusal of the whole
 * file: the gate then opens nothing beyond the public internet, which is
 * the safe direction, and says why.  Refusing the daemon over a typo
 * would take every agent down for one list.
 */
static void
warn_about_egress(ClawtConfig *self)
{
    g_auto(GStrv) allow = clawt_config_get_string_list(self, "egress.allow");
    g_autoptr(GError) bad = NULL;
    g_autoptr(ClawtEgressAllowlist) list =
        clawt_egress_allowlist_new((const gchar * const *)allow, &bad);

    if (list == NULL)
        g_ptr_array_add(self->warnings, g_strdup_printf(
            "%s; until it is fixed egress.allow opens nothing, so gated "
            "agents reach public addresses only", bad->message));
}

static void reload_agents_from_root(ClawtConfig *self);

/*
 * The agent list: the file's agents, then the scratch agents (0.50.0),
 * which live in a tree of their own so no save, revision or export ever
 * renders them.
 */
static void
reload_agents(ClawtConfig *self)
{
    YamlSequence *sequence;
    guint i;

    reload_agents_from_root(self);

    if (self->scratch != NULL) {
        sequence = yaml_node_get_sequence(self->scratch);

        for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
            YamlNode *element = yaml_sequence_get_element(sequence, i);
            const gchar *id = member_string(yaml_node_get_mapping(element), "id");

            if (id != NULL && clawt_config_get_agent(self, id) == NULL)
                g_ptr_array_add(self->agents,
                                clawt_agent_config_new(self, id, element));
        }
    }

    /* Ephemeral agents (0.55.0) after them, the same way. */
    if (self->ephemeral != NULL) {
        sequence = yaml_node_get_sequence(self->ephemeral);

        for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
            YamlNode *element = yaml_sequence_get_element(sequence, i);
            const gchar *id = member_string(yaml_node_get_mapping(element), "id");

            if (id != NULL && clawt_config_get_agent(self, id) == NULL)
                g_ptr_array_add(self->agents,
                                clawt_agent_config_new(self, id, element));
        }
    }
}

static void
reload_agents_from_root(ClawtConfig *self)
{
    YamlNode *node;
    YamlSequence *sequence;
    guint i;
    guint length;
    g_autoptr(GHashTable) seen = NULL;
    gboolean have_chief = FALSE;

    config_edited();
    g_ptr_array_set_size(self->agents, 0);

    node = node_at_path(self->root, "agents", FALSE);
    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
        return;

    seen = g_hash_table_new(g_str_hash, g_str_equal);
    sequence = yaml_node_get_sequence(node);
    length = yaml_sequence_get_length(sequence);

    clawt_agent_confine_listing_begin();

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        ClawtAgentConfig *agent;
        const gchar *id;

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING) {
            g_ptr_array_add(self->warnings,
                g_strdup_printf("agents[%u] is not a mapping; ignored", i));
            continue;
        }

        id = member_string(yaml_node_get_mapping(element), "id");

        if (id == NULL) {
            g_ptr_array_add(self->warnings,
                g_strdup_printf("agents[%u] has no id; ignored", i));
            continue;
        }

        agent = clawt_agent_config_new(self, id, element);

        if (g_hash_table_contains(seen, id)) {
            agent_mark_shadow(agent,
                              "another agent already uses the id '%s'", id);
        } else {
            g_hash_table_add(seen, (gpointer)id);
            agent_validate(agent);
        }

        /*
         * A face nobody has drawn is a warning, never a shadow: the
         * setting is cosmetic, and clawt_face_resolve() already falls
         * back to the automatic face, so the agent runs exactly as it
         * would have.  The warning is what tells somebody why their
         * "clowd" looks like a pebble.
         */
        {
            const gchar *face = clawt_agent_config_get_string(agent, "face");

            if (!clawt_face_value_is_valid(face)) {
                g_autofree gchar *allowed = clawt_face_valid_values();

                g_ptr_array_add(self->warnings, g_strdup_printf(
                    "agent %s: face '%s' is not a shape, so it gets one "
                    "picked automatically; agents.face takes one of %s",
                    id, face, allowed));
            }
        }

        /*
         * At most one chief-of-staff.  Two would mean work addressed to the
         * fleet going to whichever happened to be found first, which is a
         * coin toss dressed up as a routing rule.
         */
        if (clawt_agent_config_get_boolean(agent, "chief_of_staff")) {
            if (have_chief)
                agent_mark_shadow(agent,
                                  "another agent is already the "
                                  "chief-of-staff; only one may be");
            else
                have_chief = TRUE;
        }

        if (clawt_agent_config_is_shadow(agent))
            g_ptr_array_add(self->warnings,
                g_strdup_printf("agent '%s' disabled: %s", id,
                                clawt_agent_config_get_shadow_reason(agent)));

        g_ptr_array_add(self->agents, agent);
    }

    clawt_agent_confine_listing_end();
}

/*
 * Is @key a member of one of the schema's lists of mappings?
 *
 * Those are reached element by element rather than by walking down from
 * the root, so a pass over the top of the file has to leave them alone.
 * The question is asked of the schema rather than by testing for known
 * prefixes, because the version that named "agents." and "rooms."
 * outright grew a bug the day a third list was added.
 */
static gboolean
key_inside_list_of(const gchar *key)
{
    const gchar *dot = strchr(key, '.');
    g_autofree gchar *head = NULL;
    const ClawtSchemaEntry *entry;

    if (dot == NULL)
        return FALSE;

    head = g_strndup(key, (gsize)(dot - key));
    entry = clawt_config_schema_lookup(head);

    return entry != NULL && entry->type == CLAWT_SCHEMA_LIST_OF;
}

/*
 * Two ways an option somebody set can do nothing, both of which used to
 * do it in silence.
 *
 * %CLAWT_SCHEMA_FLAG_INERT is the option this build accepts and does not
 * implement.  Nine of them were found at once -- accepted, saved,
 * reported back as set, and read by no code anywhere -- and the reason
 * they survived is that there is no symptom: the config parses, the
 * daemon starts, and the setting simply never happens.  Deleting the
 * keys would be worse, because then setting one produces "unknown
 * configuration key" and no clue where the option went, so instead the
 * loader says so out loud, naming the key.
 *
 * The second is a scalar option written as a YAML list.  That is not a
 * type error anywhere downstream: yaml_node_get_string() answers NULL
 * for a sequence and every getter then falls through to the default, so
 * `readers: [chief-of-staff]` is a permission somebody granted, saved,
 * and silently denied.  A denial nobody can see is the worst of the
 * outcomes available, which is why this is a warning rather than a
 * comment in the documentation.
 *
 * @section is the schema prefix @block's keys hang under -- "agents",
 * "rooms", "routines" -- or %NULL for the top of the file.  @where names
 * the element in the message, since "jitter_seconds does nothing" is no
 * use to somebody with six routines.
 */
static void
warn_block_keys(ClawtConfig *self,
                YamlNode    *block,
                const gchar *section,
                const gchar *where)
{
    const ClawtSchemaEntry *schema;
    gsize n_entries;
    gsize i;
    g_autofree gchar *prefix = (section != NULL)
                               ? g_strdup_printf("%s.", section)
                               : NULL;

    if (block == NULL)
        return;

    schema = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        const ClawtSchemaEntry *entry = &schema[i];
        const gchar *path = NULL;
        YamlNode *node;
        gboolean inert = (entry->flags & CLAWT_SCHEMA_FLAG_INERT) != 0;
        gboolean scalar = (entry->type == CLAWT_SCHEMA_STRING) ||
                          (entry->type == CLAWT_SCHEMA_PATH) ||
                          (entry->type == CLAWT_SCHEMA_SECRET);
        /*
         * An agent's enum, checked as warn_unknown_keys() checks the
         * fleet's.  That pass skips agent blocks, so `steer: always` and
         * `computer.start: lazy` loaded in silence and ran as the
         * default -- the agent's settings page then showed the default
         * as though somebody had chosen it.  Agents only: a trigger's
         * mode already says so where it is parsed.  And not the two an
         * agent already refuses with a shadow and the reason
         * (computer.type, computer.host.confine): the agent says it.
         */
        gboolean agent_enum = entry->type == CLAWT_SCHEMA_ENUM &&
                              entry->enum_type != NULL &&
                              g_strcmp0(section, "agents") == 0;

        /*
         * A number or a flag written as something else reads as 0 or as
         * false, in silence.  Not computer.container.init, which an agent
         * already refuses with a shadow and the reason.
         */
        gboolean typed = entry->type == CLAWT_SCHEMA_INT ||
                         entry->type == CLAWT_SCHEMA_BOOLEAN;

        if (!inert && !scalar && !agent_enum && !typed)
            continue;

        if (prefix == NULL) {
            if (key_inside_list_of(entry->key))
                continue;

            path = entry->key;
        } else if (g_strcmp0(section, "agents") == 0) {
            /*
             * Asked of the schema, because an agent block spells some
             * fleet options differently -- `mailbox.max_depth` for
             * `orchestration.mailbox.max_depth` -- and a second answer
             * to what an option is called inside an agent is how nine
             * settings came to be unreachable once already.
             */
            path = clawt_config_schema_agent_name(entry);
        } else if (g_str_has_prefix(entry->key, prefix)) {
            path = entry->key + strlen(prefix);
        }

        if (path == NULL)
            continue;

        node = node_at_path(block, path, FALSE);
        if (node == NULL)
            continue;

        if (inert) {
            g_ptr_array_add(self->warnings,
                (where != NULL)
                ? g_strdup_printf("%s sets '%s', which nothing in this "
                                  "build reads; the value is accepted and "
                                  "has no effect", where, entry->key)
                : g_strdup_printf("'%s' is set, and nothing in this build "
                                  "reads it; the value is accepted and has "
                                  "no effect", entry->key));
            continue;
        }

        if (typed) {
            g_autoptr(GError) why = NULL;

            if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR &&
                g_strcmp0(path, CLAWT_CONTAINER_INIT_KEY) != 0 &&
                !clawt_config_schema_check_text(entry, path,
                                                yaml_node_get_string(node),
                                                &why)) {
                /* A number that is out of range is still that number. */
                gboolean whole = entry->type == CLAWT_SCHEMA_INT &&
                    g_ascii_string_to_signed(yaml_node_get_string(node), 10,
                                             G_MININT64, G_MAXINT64, NULL,
                                             NULL);
                g_autofree gchar *said = g_strdup_printf(
                    "%s%s%s%s",
                    (where != NULL) ? where : "", (where != NULL) ? ": " : "",
                    why->message,
                    whole ? ""
                    : entry->type == CLAWT_SCHEMA_INT
                        ? "; it reads as the number it starts with, or 0"
                        : "; it reads as false");

                /* once: two rows can spell one path inside an agent */
                if (!g_ptr_array_find_with_equal_func(self->warnings, said,
                                                      g_str_equal, NULL))
                    g_ptr_array_add(self->warnings, g_steal_pointer(&said));
            }

            continue;
        }

        if (agent_enum && (g_strcmp0(path, "computer.type") == 0 ||
                           g_strcmp0(path, "computer.host.confine") == 0 ||
                           g_strcmp0(path, "prompt.tools_listing") == 0))
            continue;

        if (agent_enum) {
            const gchar *written =
                (yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
                ? yaml_node_get_string(node) : NULL;
            gint parsed = 0;

            if (written != NULL &&
                !clawt_enum_from_nick(entry->enum_type(), written, &parsed)) {
                g_autofree gchar *allowed =
                    clawt_enum_nick_list(entry->enum_type());
                gchar *said = g_strdup_printf(
                    "%s: '%s' is not a value of '%s'; using the default "
                    "'%s'. It is one of: %s",
                    (where != NULL) ? where : "an agent", written, path,
                    (entry->default_value != NULL) ? entry->default_value
                                                   : "",
                    allowed);
                guint w;

                /*
                 * Once: a fleet default and the agent's own key can
                 * spell the same path inside an agent.
                 */
                for (w = 0; w < self->warnings->len; w++) {
                    if (g_strcmp0(g_ptr_array_index(self->warnings, w),
                                  said) == 0) {
                        g_clear_pointer(&said, g_free);
                        break;
                    }
                }

                if (said != NULL)
                    g_ptr_array_add(self->warnings, said);
            }

            continue;
        }

        if (scalar &&
            yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
            g_ptr_array_add(self->warnings,
                (where != NULL)
                ? g_strdup_printf("%s writes '%s' as a list; it is a "
                                  "comma-separated string, so as written "
                                  "it reads back as unset", where,
                                  entry->key)
                : g_strdup_printf("'%s' is written as a list; it is a "
                                  "comma-separated string, so as written "
                                  "it reads back as unset", entry->key));
        }
    }
}

/*
 * The same two checks inside every list of mappings the schema declares.
 *
 * A list is not a section, so warn_unknown_keys() never descends into
 * one and neither would the pass above -- which would leave a room's
 * max_hops and a routine's jitter_seconds, two of the nine, as the only
 * cases the whole mechanism could not see.  Driven from the schema so a
 * list added later is covered without anybody remembering to come back
 * here.
 */
static void
warn_block_keys_in_lists(ClawtConfig *self)
{
    const ClawtSchemaEntry *schema;
    gsize n_entries;
    gsize i;

    schema = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        YamlNode *list;
        YamlSequence *sequence;
        guint j;
        guint length;

        if (schema[i].type != CLAWT_SCHEMA_LIST_OF)
            continue;

        list = node_at_path(self->root, schema[i].key, FALSE);

        if (list == NULL ||
            yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
            continue;

        sequence = yaml_node_get_sequence(list);
        length = yaml_sequence_get_length(sequence);

        for (j = 0; j < length; j++) {
            YamlNode *element = yaml_sequence_get_element(sequence, j);
            const gchar *id;
            g_autofree gchar *where = NULL;

            if (element == NULL ||
                yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
                continue;

            id = member_string(yaml_node_get_mapping(element), "id");

            where = (id != NULL)
                    ? g_strdup_printf("%s '%s'", schema[i].key, id)
                    : g_strdup_printf("%s[%u]", schema[i].key, j);

            warn_block_keys(self, element, schema[i].key, where);
        }
    }
}

/*
 * Walks the loaded tree and warns about keys the schema does not know.
 *
 * A warning rather than an error: a typo should be visible without being
 * fatal, and a key from a newer version should not stop an older daemon.
 */
static void
warn_unknown_keys(ClawtConfig *self,
                  YamlNode    *node,
                  const gchar *prefix)
{
    YamlMapping *mapping;
    GList *members;
    GList *l;

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return;

    mapping = yaml_node_get_mapping(node);
    members = yaml_mapping_get_members(mapping);

    for (l = members; l != NULL; l = l->next) {
        const gchar *key = l->data;
        g_autofree gchar *full = (prefix != NULL)
                                 ? g_strdup_printf("%s.%s", prefix, key)
                                 : g_strdup(key);
        const ClawtSchemaEntry *entry;

        if (g_strcmp0(full, "agents") == 0 || g_strcmp0(full, "rooms") == 0)
            continue;

        entry = clawt_config_schema_lookup(full);

        if (entry == NULL) {
            g_ptr_array_add(self->warnings,
                g_strdup_printf("unknown configuration key '%s'", full));
            continue;
        }

        if (entry->type == CLAWT_SCHEMA_SECTION) {
            warn_unknown_keys(self, yaml_mapping_get_member(mapping, key),
                              full);
            continue;
        }

        /*
         * A value an enum does not have is worth the same warning as a
         * key it does not have, and for a stronger reason.
         *
         * An unknown key reaches nothing; a misspelt enum reaches
         * clawt_config_get_enum(), which could not parse it and
         * returned 0 -- and 0 is a real, documented value of every one
         * of these types.  `restart: sometimes` was silently `never`,
         * `overflow: reject` silently `block-sender`.  The getters now
         * fall back to the documented default instead, and this is
         * where somebody is told they typed it.
         */
        if (entry->type == CLAWT_SCHEMA_ENUM && entry->enum_type != NULL) {
            const gchar *written = lookup_string(self->root, full);
            gint parsed = 0;

            if (written != NULL &&
                !clawt_enum_from_nick(entry->enum_type(), written, &parsed)) {
                g_autofree gchar *allowed =
                    clawt_enum_nick_list(entry->enum_type());

                g_ptr_array_add(self->warnings,
                    g_strdup_printf("'%s' is not a value of '%s'; using the "
                                    "default '%s'. It is one of: %s",
                                    written, full,
                                    (entry->default_value != NULL)
                                    ? entry->default_value : "",
                                    allowed));
            }
        }
    }

    g_list_free(members);
}

static void
warn_unknown_agent_keys_in(ClawtConfig *self,
                           YamlNode    *node,
                           const gchar *prefix,
                           const gchar *where)
{
    YamlMapping *mapping;
    GList *members;
    GList *l;

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
        return;

    mapping = yaml_node_get_mapping(node);
    members = yaml_mapping_get_members(mapping);

    for (l = members; l != NULL; l = l->next) {
        const gchar *key = l->data;
        g_autofree gchar *full = (prefix != NULL)
                                 ? g_strdup_printf("%s.%s", prefix, key)
                                 : g_strdup(key);
        g_auto(GStrv) meant = NULL;
        g_autofree gchar *listed = NULL;

        switch (clawt_config_schema_agent_path(full)) {
        case CLAWT_SCHEMA_AGENT_PATH_SECTION:
            warn_unknown_agent_keys_in(self,
                yaml_mapping_get_member(mapping, key), full, where);
            break;
        case CLAWT_SCHEMA_AGENT_PATH_UNKNOWN:
            meant = clawt_config_schema_agent_path_candidates(full);
            listed = g_strjoinv("' or '", meant);
            g_ptr_array_add(self->warnings, (*listed != '\0')
                ? g_strdup_printf("%s sets '%s', which no agent has, so it "
                                  "does nothing; did you mean '%s'?",
                                  where, full, listed)
                : g_strdup_printf("%s sets '%s', which no agent has, so it "
                                  "does nothing", where, full));
            break;
        case CLAWT_SCHEMA_AGENT_PATH_SETTING:
        case CLAWT_SCHEMA_AGENT_PATH_FREE:
        default:
            break;
        }
    }

    g_list_free(members);
}

static void
warn_unknown_agent_keys(ClawtConfig *self)
{
    YamlNode *node = node_at_path(self->root, "agents", FALSE);
    YamlSequence *sequence;
    guint length;
    guint i;

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
        return;

    sequence = yaml_node_get_sequence(node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        const gchar *id;
        g_autofree gchar *where = NULL;

        if (element == NULL ||
            yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        id = member_string(yaml_node_get_mapping(element), "id");
        where = (id != NULL) ? g_strdup_printf("agents '%s'", id)
                             : g_strdup_printf("agents[%u]", i);

        warn_unknown_agent_keys_in(self, element, NULL, where);
    }
}

/*
 * Reports room members that cannot name anybody.
 *
 * Rooms are the one list `warn_unknown_keys()` skips, so nothing looked
 * at them at all -- and the failure this catches is quiet in the worst
 * direction.  `members: alice,bob,oryx-research` is one member, not
 * three, so the room has fewer than three members, so
 * clawt_room_is_group() is FALSE, so the require_mention resolver
 * returns FALSE and the room answers *everything*.  A typo turned the
 * mention gate off, which is the opposite of what the author asked for,
 * and the only visible trace was a sidebar reading "1 members".  It
 * also kept clawt_config_agent_is_in_a_group_room() from seeing a
 * group, so the members never got `room` routing either.
 *
 * A warning rather than an error: a fleet is edited by hand and
 * half-built states are ordinary, and one bad room must not stop the
 * daemon starting the other nine.
 */
static void
warn_about_rooms(ClawtConfig *self)
{
    YamlNode *node;
    YamlSequence *sequence;
    guint i;
    guint length;

    node = node_at_path(self->root, "rooms", FALSE);

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
        return;

    sequence = yaml_node_get_sequence(node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *entry = yaml_sequence_get_element(sequence, i);
        g_auto(GStrv) members = NULL;
        const gchar *id;
        gsize j;

        if (entry == NULL ||
            yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
            continue;

        id = member_string(yaml_node_get_mapping(entry), "id");
        members = node_to_strv(node_at_path(entry, "members", FALSE));

        for (j = 0; members != NULL && members[j] != NULL; j++) {
            const gchar *refusal = room_member_refusal(members[j]);

            if (refusal == NULL)
                continue;

            /*
             * The raw list, not the filtered one: this is the only
             * place that still knows what was written, and naming the
             * value is what makes the message actionable.
             */
            g_ptr_array_add(self->warnings,
                g_strdup_printf("room '%s': member '%s' is ignored -- %s",
                                (id != NULL) ? id : "", members[j],
                                refusal));
        }
    }
}

/*
 * What each trigger as written will actually do, said once at load.
 *
 * Here rather than in reload_triggers(), which also runs on every add and
 * remove -- a warning per reload would repeat itself each time a client
 * touched an unrelated trigger.  The rules themselves are in
 * clawt_trigger_warnings(), so the loader and `config validate` cannot
 * disagree about them.
 */
static void
warn_about_triggers(ClawtConfig *self)
{
	guint i;

	for (i = 0; i < self->triggers->len; i++) {
		g_auto(GStrv) warnings = clawt_trigger_warnings(
			g_ptr_array_index(self->triggers, i));
		guint w;

		for (w = 0; warnings != NULL && warnings[w] != NULL; w++)
			g_ptr_array_add(self->warnings, g_strdup(warnings[w]));
	}
}

/*
 * What makes a call fail before anybody speaks, said once at load: hours
 * that cannot be read keep every agent from ringing, a name that is no
 * Matrix id is rung nowhere, and a voice model that is not set up answers
 * for nobody.  Each is said again where it bites, which may be at night.
 */
static void
warn_about_calls(ClawtConfig *self)
{
	const gchar *quiet = clawt_config_get_string(self, "calls.quiet_hours");
	const gchar *user = clawt_config_get_string(self, "calls.matrix_user");
	gint start = 0;
	gint end = 0;
	guint i;

	if (quiet != NULL && *quiet != '\0' &&
	    !clawt_notify_parse_quiet_hours(quiet, &start, &end))
		g_ptr_array_add(self->warnings, g_strdup_printf(
			"calls.quiet_hours '%s' cannot be read (it is written as "
			"22:00-08:00), so no agent may ring you at all", quiet));
	if (user != NULL && *user != '\0' &&
	    (*user != '@' || strchr(user, ':') == NULL))
		g_ptr_array_add(self->warnings, g_strdup_printf(
			"calls.matrix_user '%s' is no Matrix id (it is written as "
			"@you:example.org), so nobody is rung there", user));
	if (clawt_config_get_enum(self, "calls.realtime.service") !=
	    CLAWT_CALL_REALTIME_SERVICE_NONE)
		return;
	for (i = 0; i < self->agents->len; i++) {
		ClawtAgentConfig *agent = g_ptr_array_index(self->agents, i);

		if (clawt_agent_config_get_enum(agent, "calls.mode") ==
		    CLAWT_CALL_MODE_REALTIME)
			g_ptr_array_add(self->warnings, g_strdup_printf(
				"agent '%s': calls.mode is realtime and "
				"calls.realtime.service is none, so it cannot be called",
				clawt_agent_config_get_id(agent)));
	}
}

/*
 * A routine that cannot do what it says, said once at load.  A warning:
 * the file loads, and every other routine in it runs.  The daemon refuses
 * the same thing where it is written (clawt_daemon_routine_save()).
 */
static void
warn_about_routines(ClawtConfig *self)
{
    guint i;

    for (i = 0; i < self->routines->len; i++) {
        ClawtRoutine *routine = g_ptr_array_index(self->routines, i);
        g_autofree gchar *read_as = NULL;
        g_autoptr(GError) unread = NULL;
        g_autoptr(GError) why = NULL;

        read_as = clawt_routine_get_cron(routine, &unread);

        if (!clawt_routine_check(routine, &why)) {
            /* a schedule that cannot be read was said where it was read */
            if (unread == NULL ||
                !g_str_has_suffix(why->message, unread->message))
                g_ptr_array_add(self->warnings, g_strdup(why->message));

            continue;
        }

        /* `every` decides when a conditional one is checked, not these. */
        if (clawt_routine_get_interval(routine) > 0 ||
            clawt_routine_check_schedule(routine, &why))
            continue;

        if (read_as != NULL)
            g_ptr_array_add(self->warnings, g_strdup_printf(
                "routine %s: %s; it runs as cron '%s'",
                clawt_routine_get_id(routine), why->message, read_as));
    }
}

/*
 * Container computers sharing a writable folder at different SELinux
 * levels: a warning, because the config is valid and the agents start --
 * they just cannot read each other's files in there.  Teams are compared
 * by name here; the daemon, which holds the stored pairs, compares the
 * pairs themselves on the Fleet page.
 */
static void
warn_about_selinux_levels(ClawtConfig *self)
{
    g_auto(GStrv) warnings =
        clawt_selinux_level_shared_mount_warnings(self, NULL);
    guint i;

    for (i = 0; warnings != NULL && warnings[i] != NULL; i++)
        g_ptr_array_add(self->warnings, g_strdup(warnings[i]));
}

static gboolean check_agent_provider(const gchar *provider, const gchar *key,
                                     GError **error);

/*
 * An integration's own values that are none of its type's.  Only the keys
 * whose choices the schema does not know: a schema enum is checked with
 * the rest of the block, in warn_block_keys().
 */
static void
warn_about_integration_values(ClawtConfig *self)
{
    static const gchar *const prefix = "integrations.";
    const ClawtSchemaEntry *entries;
    gsize n_entries = 0;
    guint i;
    gsize k;

    entries = clawt_config_schema_get(&n_entries);

    for (i = 0; i < self->integrations->len; i++) {
        ClawtIntegrationConfig *instance =
            g_ptr_array_index(self->integrations, i);

        for (k = 0; k < n_entries; k++) {
            const gchar *leaf;
            g_autofree gchar *text = NULL;
            g_autoptr(GError) why = NULL;

            if (!g_str_has_prefix(entries[k].key, prefix) ||
                (entries[k].type != CLAWT_SCHEMA_STRING &&
                 entries[k].type != CLAWT_SCHEMA_STRING_LIST))
                continue;

            leaf = entries[k].key + strlen(prefix);

            if (strchr(leaf, '.') != NULL ||
                !clawt_integration_config_has_key(instance, NULL, leaf))
                continue;

            if (entries[k].type == CLAWT_SCHEMA_STRING_LIST) {
                g_auto(GStrv) words = clawt_integration_config_get_string_list(
                    instance, NULL, leaf);

                text = (words != NULL) ? g_strjoinv(",", words) : NULL;
            } else {
                text = g_strdup(clawt_integration_config_get_string(
                    instance, NULL, leaf));
            }

            if (!(g_str_equal(leaf, "url") &&
                  g_strcmp0(clawt_integration_config_get_type_id(instance),
                            "connector") == 0
                  ? clawt_connector_check_url(
                        self, clawt_integration_config_get_string(
                                  instance, NULL, "provider"), text, &why)
                  : clawt_integration_check_value(
                        clawt_integration_config_get_type_id(instance), leaf,
                        text, &why)))
                g_ptr_array_add(self->warnings, g_strdup_printf(
                    "integration '%s': %s",
                    clawt_integration_config_get_name(instance),
                    why->message));
        }
    }
}

/*
 * A provider no agent can run on, in the fleet's default or an agent's
 * own block.  A warning: the file loads, and that agent's turns fail.
 */
static void
warn_about_providers(ClawtConfig *self)
{
    g_autoptr(GError) fleet = NULL;
    guint i;

    if (!check_agent_provider(clawt_config_get_string(self,
                                                      "defaults.provider"),
                              "defaults.provider", &fleet))
        g_ptr_array_add(self->warnings, g_strdup(fleet->message));

    for (i = 0; i < self->agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(self->agents, i);
        g_autoptr(GError) why = NULL;

        /* its own only: an inherited one is said once, above */
        if (clawt_agent_config_has_key(agent, "model.provider") &&
            !check_agent_provider(
                clawt_agent_config_get_string(agent, "model.provider"),
                "model.provider", &why))
            g_ptr_array_add(self->warnings, g_strdup_printf(
                "agent '%s': %s", clawt_agent_config_get_id(agent),
                why->message));
    }
}

/*
 * model.refused_drafts: drop on a CLI that cannot drop one.  A warning:
 * the agent works, but somebody who set it expects their Stop hook to
 * decide what is sent, and there it does not.
 */
static void
warn_about_refused_drafts(ClawtConfig *self)
{
    guint i;

    for (i = 0; i < self->agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(self->agents, i);
        const gchar *notice = clawt_refused_drafts_notice(
            (ClawtRefusedDrafts)clawt_agent_config_get_enum(
                agent, "model.refused_drafts"),
            clawt_agent_config_get_string(agent, "model.provider"));

        if (notice != NULL)
            g_ptr_array_add(self->warnings, g_strdup_printf(
                "agent '%s': model.refused_drafts is drop. %s",
                clawt_agent_config_get_id(agent), notice));
    }
}

/*
 * A mount or a confine_paths entry that would show daemon.sock, every
 * agent socket, or a desktop VNC password inside a box.  Said at load,
 * the same sentences clawt_config_validate() returns and team.list
 * shows.
 */
static void
warn_about_socket_mounts(ClawtConfig *self)
{
    g_auto(GStrv) warnings = clawt_mount_socket_exposure_warnings(self);
    guint i;

    for (i = 0; warnings != NULL && warnings[i] != NULL; i++)
        g_ptr_array_add(self->warnings, g_strdup(warnings[i]));
}

/*
 * checkout.provenance, checkout.identity and checkout.trailers decide
 * whose name a commit bears and whether it says an agent made it, so a
 * value a key does not have stops the load: a default stood in for a
 * typo would commit under the identity, or with the trailers, the
 * operator meant to turn off.
 */
static gboolean
validate_checkout(ClawtConfig *self, GError **error)
{
    const gchar *identity = lookup_string(self->root, "checkout.identity");
    const gchar *trailers = lookup_string(self->root, "checkout.trailers");
    const gchar *provenance = lookup_string(self->root, "checkout.provenance");
    gint parsed = 0;

    if (provenance != NULL && !clawt_boolean_from_text(provenance, NULL)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "checkout.provenance: '%s' is not true or false",
                    provenance);
        return FALSE;
    }

    if (identity != NULL &&
        !clawt_enum_from_nick(CLAWT_TYPE_CHECKOUT_IDENTITY, identity,
                              &parsed)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "checkout.identity: '%s' is not agent or operator",
                    identity);
        return FALSE;
    }

    if (trailers != NULL && !clawt_boolean_from_text(trailers, NULL)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "checkout.trailers: '%s' is not true or false",
                    trailers);
        return FALSE;
    }

    return TRUE;
}

static ClawtConfig *
config_from_parser(YamlParser *parser, const gchar *path, GError **error)
{
    ClawtConfig *self;
    YamlNode *root;

    root = yaml_parser_get_root(parser);

    if (root != NULL &&
        yaml_node_get_node_type(root) != YAML_NODE_MAPPING) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "the configuration must be a mapping at the top "
                            "level");
        return NULL;
    }

    self = clawt_config_new();
    self->path = g_strdup(path);

    /*
     * An empty or comment-only file is legitimate: a daemon on schema
     * defaults is a working daemon, and demanding content before the first
     * run would make it a chicken-and-egg problem.
     */
    if (root != NULL) {
        g_clear_pointer(&self->root, yaml_node_unref);
        self->root = yaml_node_ref(root);
    }

    if (!validate_checkout(self, error)) {
        g_object_unref(self);
        return NULL;
    }

    warn_unknown_keys(self, self->root, NULL);
    warn_block_keys(self, self->root, NULL, NULL);
    warn_block_keys_in_lists(self);
    warn_unknown_agent_keys(self);
    warn_about_rooms(self);
    warn_about_egress(self);
    reload_agents(self);
    warn_about_selinux_levels(self);
    reload_integrations(self);
    /*
     * After the integrations exist. accounts.config_dir is readable
     * from the YAML either way; a connector token_file is not, until
     * reload_integrations() has built the instance list.
     */
    warn_about_socket_mounts(self);
    warn_about_integration_values(self);
    warn_about_providers(self);
    warn_about_refused_drafts(self);
    reload_routines(self);
    warn_about_routines(self);
    reload_triggers(self);
    warn_about_triggers(self);
    warn_about_calls(self);

    return self;
}

ClawtConfig *
clawt_config_load(const gchar *path, GError **error)
{
    g_autoptr(YamlParser) parser = NULL;
    g_autofree gchar *resolved = NULL;

    if (path != NULL)
        resolved = clawt_expand_path(path);
    else
        resolved = g_build_filename(g_get_home_dir(), ".clawtilla",
                                    "config.yaml", NULL);

    if (!g_file_test(resolved, G_FILE_TEST_EXISTS)) {
        ClawtConfig *self = clawt_config_new();

        self->path = g_steal_pointer(&resolved);
        return self;
    }

    /*
     * Read once, and both parsed and hashed from those bytes: a hash of
     * a second read could describe an edit made between the two.
     */
    {
        g_autofree gchar *contents = NULL;
        gsize length = 0;
        ClawtConfig *self;

        if (!g_file_get_contents(resolved, &contents, &length, error)) {
            g_prefix_error(error, "%s: ", resolved);
            return NULL;
        }

        parser = yaml_parser_new();
        yaml_parser_set_capture_comments(parser, TRUE);

        if (!yaml_parser_load_from_data(parser, contents, (gssize)length,
                                        error)) {
            g_prefix_error(error, "%s: ", resolved);
            return NULL;
        }

        self = config_from_parser(parser, resolved, error);
        if (self != NULL)
            self->file_hash = g_compute_checksum_for_data(
                G_CHECKSUM_SHA256, (const guchar *)contents, length);

        return self;
    }
}

ClawtConfig *
clawt_config_load_from_string(const gchar *yaml, GError **error)
{
    g_autoptr(YamlParser) parser = NULL;

    g_return_val_if_fail(yaml != NULL, NULL);

    parser = yaml_parser_new();
    yaml_parser_set_capture_comments(parser, TRUE);

    if (!yaml_parser_load_from_data(parser, yaml, -1, error))
        return NULL;

    return config_from_parser(parser, NULL, error);
}

gchar *
clawt_config_to_string(ClawtConfig *self)
{
    g_autoptr(YamlGenerator) generator = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    generator = yaml_generator_new();
    yaml_generator_set_emit_comments(generator, TRUE);
    yaml_generator_set_root(generator, self->root);

    return yaml_generator_to_data(generator, NULL, NULL);
}

/* The one observer of saves: the daemon's revision history. */
static ClawtConfigSaveObserver save_observer = NULL;
static gpointer save_observer_data = NULL;

gboolean
clawt_config_file_unchanged(ClawtConfig *self, GError **error)
{
    g_autofree gchar *contents = NULL;
    g_autofree gchar *now = NULL;
    g_autoptr(GError) local = NULL;
    gsize length = 0;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    if (self->path == NULL)
        return TRUE;

    if (!g_file_get_contents(self->path, &contents, &length, &local)) {
        /* No file then and none now: nothing to lose. */
        if (g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT) &&
            self->file_hash == NULL)
            return TRUE;
        if (!g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            g_propagate_prefixed_error(error, g_steal_pointer(&local),
                                       "%s could not be read back before "
                                       "saving: ", self->path);
            return FALSE;
        }
    } else {
        now = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                          (const guchar *)contents, length);
        if (g_strcmp0(now, self->file_hash) == 0)
            return TRUE;
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_CONFLICT,
                "%s changed on disk since clawtilla loaded it, and saving "
                "would overwrite that change; nothing was saved. Run "
                "`clawtilla config reload` and try again.", self->path);
    return FALSE;
}

/* ── Saves off the main loop (VENTURE #243) ────────────────────────── */

ClawtConfigSave *
clawt_config_save_ref(ClawtConfigSave *save)
{
    g_atomic_int_inc(&save->ref);
    return save;
}

void
clawt_config_save_unref(ClawtConfigSave *save)
{
    if (save == NULL || !g_atomic_int_dec_and_test(&save->ref))
        return;

    g_object_unref(save->config);
    g_free(save->path);
    g_free(save->text);
    g_free(save->hash);
    g_free(save->actor);
    g_free(save->via);
    g_free(save->note);
    g_clear_error(&save->error);
    g_ptr_array_unref(save->waiters);
    g_free(save);
}

/*
 * Whether @text, about to become the file, loads again: read back with
 * the parser a start uses.  The daemon keeps running on its own copy
 * whatever the file holds, so a text that does not load is found out at
 * the next start, by a daemon that will not come up.  Better refused
 * here, with the good file still in place.
 */
static gboolean
check_loads_back(const gchar *path, const gchar *text, GError **error)
{
    g_autoptr(YamlParser) parser = yaml_parser_new();
    g_autoptr(GError) local = NULL;
    YamlNode *root;

    if (yaml_parser_load_from_data(parser, text, -1, &local)) {
        root = yaml_parser_get_root(parser);
        if (root == NULL || yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
            return TRUE;
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE,
                "the configuration as it would be written does not load "
                "again (%s), so nothing was saved and %s is as it was. A "
                "value set just now is the likely cause. Run `clawtilla "
                "config reload` to go back to the file.",
                local != NULL ? local->message
                              : "it is not a mapping at the top level",
                path);
    return FALSE;
}

/*
 * Writes the configuration file, through a link to the file it names: the
 * rename below replaces whatever has the name, so a config kept in a
 * dotfiles repository and linked into place lost its link at the first
 * save, and every later change went to a file the repository never saw.
 */
static gboolean
write_config_file(const gchar *path, const gchar *text, GError **error)
{
    g_autofree gchar *target = NULL;

    if (g_file_test(path, G_FILE_TEST_IS_SYMLINK)) {
        gchar *real = realpath(path, NULL);

        target = g_strdup(real);
        free(real);
    }

    return clawt_write_file_atomic(target != NULL ? target : path, text, -1,
                                   0600, TRUE, error);
}

/*
 * On the writer thread: the hand-edit check against what this thread
 * last wrote or was told the file held, then the atomic write.  Only
 * the disk and the job's own fields are touched here.
 */
static void
save_worker(gpointer data, gpointer user_data)
{
    ClawtConfigSave *save = data;
    ClawtConfig *self = user_data;
    g_autofree gchar *contents = NULL;
    g_autoptr(GError) local = NULL;
    GError *error = NULL;
    gsize length = 0;
    gboolean same;

    if (self->save_delay_ms > 0)
        g_usleep((gulong)self->save_delay_ms * 1000);

    if (!g_file_get_contents(save->path, &contents, &length, &local)) {
        same = g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT) &&
               self->known_hash == NULL;

        if (!same && !g_error_matches(local, G_FILE_ERROR,
                                      G_FILE_ERROR_NOENT))
            g_set_error(&error, local->domain, local->code,
                        "%s could not be read back before saving: %s",
                        save->path, local->message);
    } else {
        g_autofree gchar *now = g_compute_checksum_for_data(
            G_CHECKSUM_SHA256, (const guchar *)contents, length);

        same = g_strcmp0(now, self->known_hash) == 0;
    }

    if (error == NULL && !same && !save->force)
        g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_CONFLICT,
                    "%s changed on disk since clawtilla loaded it, and "
                    "saving would overwrite that change; nothing was saved. "
                    "Run `clawtilla config reload` and try again.",
                    save->path);

    if (error == NULL &&
        check_loads_back(save->path, save->text, &error) &&
        write_config_file(save->path, save->text, &error)) {
        g_free(self->known_hash);
        self->known_hash = g_strdup(save->hash);
    }

    g_mutex_lock(&save_lock);
    save->error = error;
    save->done = TRUE;
    g_cond_broadcast(&save_done);
    g_mutex_unlock(&save_lock);

    /*
     * The queue's reference goes with the result to the main thread and
     * is dropped there: nothing is touched here after this, so the last
     * reference to the config -- and its finalize, which waits for this
     * very thread -- can never be dropped on the writer.  The hand-back
     * is a source, never invoke.  The writer acquires the global default
     * between iterations and would apply on itself (VENTURE #1153).
     * save_wait() and wait_for_saves() still apply on their caller, and
     * apply is idempotent, so a source that lands afterwards is a no-op.
     */
    clawt_store_writer_return(save->config->save_context,
                              (GSourceFunc)clawt_config_save_apply, save,
                              (GDestroyNotify)clawt_config_save_unref);
}

/*
 * Main thread, once: the hash this config now knows the file by, the
 * save observer (revisions, change notes) told, then each waiter.
 */
gboolean
clawt_config_save_apply(ClawtConfigSave *save)
{
    guint i;

    if (save->applied)
        return G_SOURCE_REMOVE;

    save->applied = TRUE;

    if (save->config->unapplied != NULL)
        g_ptr_array_remove(save->config->unapplied, save);

    if (save->error == NULL) {
        g_free(save->config->file_hash);
        save->config->file_hash = g_strdup(save->hash);
        g_free(save->config->saved_text);
        save->config->saved_text = g_strdup(save->text);

        /*
         * Told as the request that made it: the change notes and the
         * revision history credit the save's own author, not whoever is
         * acting when it happens to land.
         */
        if (save_observer != NULL) {
            if (save->actor != NULL)
                clawt_change_actor_push(save->actor, save->via);
            save->config->saving_note = save->note;
            save_observer(save->config, save->text, save_observer_data);
            save->config->saving_note = NULL;
            if (save->actor != NULL)
                clawt_change_actor_pop();
        }
    } else {
        g_message("config: not saved: %s", save->error->message);
    }

    for (i = 0; i < save->waiters->len; i++) {
        SaveWaiter *waiter = g_ptr_array_index(save->waiters, i);

        waiter->func(save, waiter->data);
    }

    g_ptr_array_set_size(save->waiters, 0);
    return G_SOURCE_REMOVE;
}

static gboolean
save_queue(ClawtConfig *self, gchar *text, gboolean force, const gchar *note)
{
    ClawtConfigSave *save = g_new0(ClawtConfigSave, 1);

    save->force = force;
    save->note = g_strdup(note);

    save->ref = 1;
    save->config = g_object_ref(self);
    save->path = g_strdup(self->path);
    save->text = text;
    save->hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1);
    save->waiters = g_ptr_array_new_with_free_func(g_free);
    save->actor = g_strdup(clawt_change_actor_get());
    save->via = g_strdup(clawt_change_actor_get_via());

    if (self->captures != NULL)
        g_ptr_array_add(self->captures->data, clawt_config_save_ref(save));

    if (self->unapplied == NULL)
        self->unapplied = g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_config_save_unref);
    g_ptr_array_add(self->unapplied, clawt_config_save_ref(save));

    g_thread_pool_push(self->writer, save, NULL);
    return TRUE;
}

void
clawt_config_set_save_context(ClawtConfig *self, GMainContext *context)
{
    g_return_if_fail(CLAWT_IS_CONFIG(self));
    g_return_if_fail(context != NULL);

    if (self->writer != NULL)
        return;

    self->save_context = g_main_context_ref(context);
    self->known_hash = g_strdup(self->file_hash);
    self->writer = g_thread_pool_new(save_worker, self, 1, TRUE, NULL);
}

gboolean
clawt_config_capture_saves(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    if (self->writer == NULL)
        return FALSE;

    self->captures = g_slist_prepend(self->captures,
        g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_config_save_unref));
    return TRUE;
}

gboolean
clawt_config_is_capturing_saves(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    return self->captures != NULL;
}

GPtrArray *
clawt_config_take_captured_saves(ClawtConfig *self)
{
    GPtrArray *saves;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    if (self->captures == NULL)
        return NULL;

    saves = self->captures->data;
    self->captures = g_slist_delete_link(self->captures, self->captures);
    return saves;
}

void
clawt_config_save_when_done(ClawtConfigSave     *save,
                            ClawtConfigSaveFunc  func,
                            gpointer             data)
{
    SaveWaiter *waiter;

    g_return_if_fail(save != NULL && func != NULL);

    if (save->applied) {
        func(save, data);
        return;
    }

    waiter = g_new0(SaveWaiter, 1);
    waiter->func = func;
    waiter->data = data;
    g_ptr_array_add(save->waiters, waiter);
}

void
clawt_config_save_wait(ClawtConfigSave *save)
{
    g_return_if_fail(save != NULL);

    g_mutex_lock(&save_lock);

    while (!save->done)
        g_cond_wait(&save_done, &save_lock);

    g_mutex_unlock(&save_lock);

    clawt_config_save_apply(save);
}

const GError *
clawt_config_save_get_error(ClawtConfigSave *save)
{
    g_return_val_if_fail(save != NULL, NULL);

    return save->error;
}

void
clawt_config_set_save_delay_for_testing(ClawtConfig *self, guint delay_ms)
{
    g_return_if_fail(CLAWT_IS_CONFIG(self));

    self->save_delay_ms = delay_ms;
}

gboolean
clawt_config_has_unapplied_saves(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    return self->unapplied != NULL && self->unapplied->len > 0;
}

ClawtConfig *
clawt_config_load_as_saved(ClawtConfig  *self,
                           GError      **error)
{
    g_autoptr(YamlParser) parser = NULL;
    ClawtConfig *loaded;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    /*
     * Only when the file is known to hold that text: every save landed,
     * the last of them written by us.  Anything else is a reload's job.
     */
    if (self->saved_text == NULL || self->path == NULL ||
        clawt_config_has_unapplied_saves(self)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                            "no landed save to load from");
        return NULL;
    }

    parser = yaml_parser_new();
    yaml_parser_set_capture_comments(parser, TRUE);

    if (!yaml_parser_load_from_data(parser, self->saved_text, -1, error)) {
        g_prefix_error(error, "%s: ", self->path);
        return NULL;
    }

    loaded = config_from_parser(parser, self->path, error);

    if (loaded != NULL) {
        loaded->file_hash = g_strdup(self->file_hash);
        loaded->saved_text = g_strdup(self->saved_text);
    }

    return loaded;
}

void
clawt_config_wait_for_saves(ClawtConfig *self)
{
    g_return_if_fail(CLAWT_IS_CONFIG(self));

    if (self->writer == NULL)
        return;

    /* Drained and restarted: the pool has no "wait" of its own. */
    g_thread_pool_free(self->writer, FALSE, TRUE);
    self->writer = g_thread_pool_new(save_worker, self, 1, TRUE, NULL);

    /* And taken in, in order, rather than left for the loop to get to. */
    while (self->unapplied != NULL && self->unapplied->len > 0) {
        ClawtConfigSave *save = clawt_config_save_ref(
            g_ptr_array_index(self->unapplied, 0));

        clawt_config_save_apply(save);
        g_ptr_array_remove(self->unapplied, save);
        clawt_config_save_unref(save);
    }
}

gboolean
clawt_config_save(ClawtConfig *self, GError **error)
{
    g_autofree gchar *text = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    if (self->path == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE,
                            "this configuration was not loaded from a file");
        return FALSE;
    }

    /*
     * A new text is on its way to the file (an import, a restore), and
     * this copy is about to be replaced by it: written now, it would land
     * after and put the old configuration back.
     */
    if (self->replacing) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_CONFLICT,
                            "the configuration is being replaced by an "
                            "import or a restore; try again once it has been");
        return FALSE;
    }

    text = clawt_config_to_string(self);
    if (text == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE,
                            "the configuration could not be rendered");
        return FALSE;
    }

    /* On the config's own thread, once the daemon asked for that. */
    if (self->writer != NULL)
        return save_queue(self, g_steal_pointer(&text), FALSE, NULL);

    /*
     * Not over somebody's hand edit (VENTURE #228).  The daemon writes
     * the whole file, and a change made to the file since
     * it was read -- a federation: block added in an editor, a mount
     * taken out -- would be lost without a word, with the revision
     * history recording the daemon's copy as if it were meant.  So the
     * file is read back and compared with what it held when the daemon
     * last read or wrote it; a change refuses the save until the
     * operator reloads.  Same bytes with a new mtime is not a change.
     */
    if (!clawt_config_file_unchanged(self, error))
        return FALSE;

    /*
     * 0600, because credentials-by-reference still name files and
     * environment variables that say a good deal about the setup, and a
     * config nobody else can read costs nothing.
     */
    if (!check_loads_back(self->path, text, error) ||
        !write_config_file(self->path, text, error))
        return FALSE;

    /* What the file holds now is what this daemon wrote. */
    g_free(self->file_hash);
    self->file_hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text,
                                                    -1);
    g_free(self->saved_text);
    self->saved_text = g_strdup(text);

    return TRUE;
}

void
clawt_config_set_save_observer(ClawtConfigSaveObserver func,
                               gpointer                user_data)
{
    save_observer = func;
    save_observer_data = user_data;
}

gboolean
clawt_config_save_text(ClawtConfig  *self,
                       const gchar  *text,
                       const gchar  *note,
                       GError      **error)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(text != NULL, FALSE);

    if (self->path == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE,
                            "this configuration was not loaded from a file");
        return FALSE;
    }

    if (self->replacing) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_CONFLICT,
                            "the configuration is already being replaced; "
                            "try again once it has been");
        return FALSE;
    }

    /*
     * On the writer, behind every save already queued, and captured like
     * any other; from here on this copy refuses saves of its own.
     */
    if (self->writer != NULL) {
        save_queue(self, g_strdup(text), TRUE, note);
        self->replacing = TRUE;
        return TRUE;
    }

    if (!check_loads_back(self->path, text, error) ||
        !write_config_file(self->path, text, error))
        return FALSE;

    self->replacing = TRUE;
    g_free(self->file_hash);
    self->file_hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text,
                                                    -1);
    g_free(self->saved_text);
    self->saved_text = g_strdup(text);

    if (save_observer != NULL) {
        self->saving_note = note;
        save_observer(self, text, save_observer_data);
        self->saving_note = NULL;
    }

    return TRUE;
}

const gchar *
clawt_config_get_saving_note(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    return self->saving_note;
}

const gchar *
clawt_config_get_path(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    return self->path;
}

GPtrArray *
clawt_config_get_warnings(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    return self->warnings;
}

/*
 * libreclaw's session manager takes only a positive number of minutes or
 * -1 for never (g_return_val_if_fail(timeout_minutes > 0 || == -1) in
 * lc_session_manager_new()). 0 and anything below -1 are refused here
 * rather than left to crash libreclaw on session creation.
 */
static gboolean
validate_session_timeout_minutes(gint64 value, const gchar *key, GError **error)
{
	if (value == -1 || value > 0)
		return TRUE;
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		"%s must be a positive number of minutes, or -1 to never "
		"expire the session; got %" G_GINT64_FORMAT, key, value);
	return FALSE;
}

/*
 * libreclaw's session manager takes only a positive count of sessions,
 * into a gint (g_return_val_if_fail(max_sessions > 0) in
 * lc_session_manager_new()).
 */
static gboolean
validate_session_max_sessions(gint64 value, const gchar *key, GError **error)
{
	if (value > 0 && value <= G_MAXINT)
		return TRUE;
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		"%s must be a positive number of sessions no greater than %d; "
		"got %" G_GINT64_FORMAT, key, G_MAXINT, value);
	return FALSE;
}

/*
 * libreclaw reads session.max_wait_queue_depth, max_queue_wait_seconds and
 * max_parked as non-negative gints and returns its default for a negative
 * one.  0 is a real setting for all three, so it is valid.
 */
static gboolean
validate_session_non_negative(gint64 value, const gchar *key, GError **error)
{
	if (value >= 0 && value <= G_MAXINT)
		return TRUE;
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		"%s must be a whole number from 0 to %d; got %" G_GINT64_FORMAT,
		key, G_MAXINT, value);
	return FALSE;
}

/* Thresholds must have one exact value; reject signs, fractions and overflow. */
static gboolean
validate_daily_limit(const gchar *value, const gchar *key, GError **error)
{
	guint64 parsed;

	if (value != NULL && g_ascii_string_to_unsigned(value, 10, 0, G_MAXINT64,
		&parsed, NULL))
		return TRUE;
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		"%s must be a nonnegative integer micro-dollar amount no greater than %"
		G_GINT64_FORMAT, key, G_MAXINT64);
	return FALSE;
}

/*
 * A list of mappings has entries, not members: `computer.mounts.mode`
 * written as a dotted key turned the list into a mapping, and from then
 * on no shared folder could be added to it (VENTURE #1024).
 */
static gboolean
check_not_in_list(const gchar *key, GError **error)
{
	const gchar *list = clawt_config_schema_agent_list_at(key);

	if (list == NULL)
		return TRUE;

	/* the one list with a spelling as text: provider:model@account */
	if (g_str_equal(list, "model.fallbacks")) {
		if (g_str_equal(key, list))
			return TRUE;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			"'%s' is not a setting: model.fallbacks is a list. Set the "
			"whole of it, as provider:model@account entries with commas "
			"between them", key);
		return FALSE;
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		"'%s' is not a setting: %s is a list, and its entries are added "
		"and removed one at a time (`clawtilla agent mount`)", key, list);
	return FALSE;
}

/*
 * A provider an agent can run on.  The catalogue's own names first; then
 * libreclaw's, which knows the aliases a file may say (`codex`, `grok`)
 * and has the last word on what it will start.  Any other name was saved
 * and failed every turn (VENTURE #1023).
 */
static gboolean
check_agent_provider(const gchar *provider, const gchar *key, GError **error)
{
	const ClawtProviderInfo *info;
	g_autoptr(GString) offered = NULL;
	gsize n = 0;
	gsize i;

	if (provider == NULL || *provider == '\0')
		return TRUE;

	info = clawt_model_catalog_find_provider(provider);

	if ((info != NULL && info->agent) ||
	    lc_provider_type_normalize(provider, key) != NULL)
		return TRUE;

	offered = g_string_new(NULL);
	info = clawt_model_catalog_get(&n);

	for (i = 0; i < n; i++)
		if (info[i].agent)
			g_string_append_printf(offered, "%s%s",
				offered->len > 0 ? ", " : "", info[i].id);

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		"'%s' is not a provider an agent can run on (%s): it takes one "
		"of %s", provider, key, offered->str);
	return FALSE;
}

gboolean
clawt_agent_config_check_text(
	const gchar  *key,
	const gchar  *text,
	GError      **error
){
	static const gchar *const non_negative_keys[] = {
		"session.max_wait_queue_depth",
		"session.max_queue_wait_seconds",
		"session.max_parked",
		"session.max_age_minutes",
		NULL
	};
	const ClawtSchemaEntry *entry;
	gint64 number = 0;

	g_return_val_if_fail(key != NULL, FALSE);

	if (!check_not_in_list(key, error))
		return FALSE;

	entry = agent_schema_entry(key);

	if (!clawt_config_schema_check_text(entry, key, text, error))
		return FALSE;

	if (g_str_equal(key, "model.provider"))
		return check_agent_provider(text, key, error);

	/* the block inside the agent is the same integration, written there */
	if (g_str_has_prefix(key, "integrations.")) {
		g_auto(GStrv) parts = g_strsplit(key, ".", 3);

		if (g_strv_length(parts) == 3 &&
		    !clawt_integration_check_value(parts[1], parts[2], text, error))
			return FALSE;
	}

	if (entry == NULL || entry->type != CLAWT_SCHEMA_INT ||
	    text == NULL || *text == '\0')
		return TRUE;

	/*
	 * The ranges clawt_config_validate() holds an agent to.  A value it
	 * would refuse is refused where it arrives: accepted, it stops the
	 * next `config reload` instead, a long way from who typed it.
	 */
	g_ascii_string_to_signed(text, 10, G_MININT64, G_MAXINT64, &number,
	                         NULL);

	if (g_str_equal(key, "daily_agent_budget_micros"))
		return validate_daily_limit(text, key, error);
	if (g_str_equal(key, "session.timeout_minutes"))
		return validate_session_timeout_minutes(number, key, error);
	if (g_str_equal(key, "session.max_sessions"))
		return validate_session_max_sessions(number, key, error);
	if (g_strv_contains(non_negative_keys, key))
		return validate_session_non_negative(number, key, error);

	return TRUE;
}

/*
 * @message with every "computer.container." replaced by @spelling, so a
 * refusal about a fleet default names the key as the file writes it.
 */
static gchar *
respell_limit_message(const gchar *message, const gchar *spelling)
{
    g_auto(GStrv) parts = g_strsplit(message, "computer.container.", -1);

    return g_strjoinv(spelling, parts);
}

/*
 * One level's limits -- the fleet's or a team's -- read into a set, the
 * whole-number keys refused here when they are not numbers.
 */
static ClawtContainerLimits *
limits_at(YamlNode *root, const gchar *prefix, GError **error)
{
    g_autoptr(ClawtContainerLimits) limits = clawt_container_limits_new();
    guint i;

    for (i = 0; i < CLAWT_CONTAINER_LIMIT_KEYS; i++) {
        const gchar *key = clawt_container_limit_key_nth(i);
        g_autofree gchar *path = g_strconcat(
            prefix, key + strlen("computer.container."), NULL);

        if (!clawt_container_limits_set_key(limits, key,
                                            lookup_string(root, path),
                                            error))
            return NULL;
    }

    return g_steal_pointer(&limits);
}

/*
 * Every container limit in the file, at all three levels, against this
 * host: the fleet's defaults and each team's on their own -- a default
 * nobody uses yet is still a default somebody will -- and each container
 * or distrobox agent's effective set, which is where levels contradict
 * each other (a team's memory_swap under an agent's own memory).
 */
static gboolean
validate_container_limits(ClawtConfig *self, GError **error)
{
    guint host_cpus = clawt_host_cpu_count();
    YamlNode *teams;
    guint i;

    {
        g_autoptr(GError) why = NULL;
        g_autoptr(ClawtContainerLimits) fleet =
            limits_at(self->root, "defaults.container.", &why);

        if (fleet == NULL ||
            !clawt_container_limits_validate_level(fleet, host_cpus,
                                                   &why)) {
            g_autofree gchar *said =
                respell_limit_message(why->message, "defaults.container.");

            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_CONFIG_INVALID, said);
            return FALSE;
        }
    }

    teams = node_at_path(self->root, "teams", FALSE);

    if (teams != NULL && yaml_node_get_node_type(teams) == YAML_NODE_SEQUENCE) {
        YamlSequence *sequence = yaml_node_get_sequence(teams);

        for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
            YamlNode *entry = yaml_sequence_get_element(sequence, i);
            g_autoptr(GError) why = NULL;
            g_autoptr(ClawtContainerLimits) team = NULL;
            const gchar *id;

            if (entry == NULL ||
                yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
                continue;

            id = member_string(yaml_node_get_mapping(entry), "id");
            team = limits_at(entry, "computer.container.", &why);

            if (team == NULL ||
                !clawt_container_limits_validate_level(team, host_cpus,
                                                       &why)) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "team %s: %s", id != NULL ? id : "(no id)",
                            why->message);
                return FALSE;
            }
        }
    }

    for (i = 0; i < self->agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(self->agents, i);
        g_autoptr(ClawtContainerLimits) limits = clawt_container_limits_new();
        g_autoptr(GString) inherited = g_string_new(NULL);
        g_autoptr(GError) why = NULL;
        gint type = clawt_agent_config_get_enum(agent, "computer.type");
        guint k;

        /* Only the two backends that are a podman container read them. */
        if (type != CLAWT_COMPUTER_CONTAINER && type != CLAWT_COMPUTER_DISTROBOX)
            continue;

        for (k = 0; k < CLAWT_CONTAINER_LIMIT_KEYS; k++) {
            const gchar *key = clawt_container_limit_key_nth(k);
            ClawtSettingSource source = CLAWT_SETTING_FROM_NONE;
            const gchar *team = NULL;
            const gchar *value = clawt_agent_config_get_container_limit(
                agent, key, &source, &team);

            if (!clawt_container_limits_set_key(limits, key, value, &why)) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "agent %s: %s", clawt_agent_config_get_id(agent),
                            why->message);
                return FALSE;
            }

            if (source == CLAWT_SETTING_FROM_TEAM)
                g_string_append_printf(inherited, "%s%s from team %s",
                                       inherited->len > 0 ? "; " : "",
                                       key + strlen("computer.container."),
                                       team);
            else if (source == CLAWT_SETTING_FROM_DEFAULTS)
                g_string_append_printf(inherited, "%s%s from defaults",
                                       inherited->len > 0 ? "; " : "",
                                       key + strlen("computer.container."));
        }

        if (!clawt_container_limits_validate_for_host(limits, host_cpus,
                                                      &why)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "agent %s: %s%s%s%s", clawt_agent_config_get_id(agent),
                        why->message,
                        inherited->len > 0 ? " (" : "",
                        inherited->str,
                        inherited->len > 0 ? ")" : "");
            return FALSE;
        }
    }

    return TRUE;
}

/*
 * A conditional routine is a schedule plus a tree.  The schema accepts
 * the keys; this is the part a type cannot say: `when` is required
 * exactly when kind is conditional, a duration is a duration, and the
 * tree's own fields validate with a path (`when.any[1].stdout_matches`).
 */
static gboolean
validate_routine_duration(const gchar *id, const gchar *key,
                          const gchar *text, GError **error)
{
    gint64 seconds = 0;

    if (text == NULL || *text == '\0')
        return TRUE;

    if (clawt_condition_parse_duration(text, &seconds, NULL))
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                "routine %s: %s: must be a duration (30s, 5m, 1h)",
                id, key);

    return FALSE;
}

/*
 * One routine, judged as a whole.  `config validate`, the load's warnings
 * and the daemon's save all ask this, so a save cannot write a routine
 * that the check would then call broken (VENTURE #1023).
 */
gboolean
clawt_routine_check(ClawtRoutine *routine, GError **error)
{
    const gchar *id = clawt_routine_get_id(routine);
    const gchar *kind = clawt_routine_get_string(routine, "kind");
    const gchar *fire = clawt_routine_get_string(routine, "fire");
    const gchar *every = NULL;
    const gchar *cooldown = NULL;
    gboolean conditional;

    if (g_strcmp0(kind, "simple") != 0 &&
        g_strcmp0(kind, "conditional") != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "routine %s: kind: must be simple or conditional",
                    id);
        return FALSE;
    }

    /* What its result is notified with (VENTURE #246). */
    {
        const gchar *notify = clawt_routine_get_string(routine,
                                                       "notify_result");
        gint value;

        if (!clawt_enum_from_nick(CLAWT_TYPE_ROUTINE_NOTIFY, notify,
                                  &value)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "routine %s: notify_result: must be full, "
                        "summary or none", id);
            return FALSE;
        }
    }

    if (g_strcmp0(fire, "on_change") != 0 &&
        g_strcmp0(fire, "while_true") != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "routine %s: fire: must be on_change or while_true",
                    id);
        return FALSE;
    }

    conditional = (g_strcmp0(kind, "conditional") == 0);

    if (conditional && !clawt_routine_has_key(routine, "when")) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "routine %s: a conditional routine needs when", id);
        return FALSE;
    }

    if (!conditional && clawt_routine_has_key(routine, "when")) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "routine %s: when belongs on a conditional routine",
                    id);
        return FALSE;
    }

    if (clawt_routine_has_key(routine, "every"))
        every = clawt_routine_get_string(routine, "every");

    if (clawt_routine_has_key(routine, "cooldown"))
        cooldown = clawt_routine_get_string(routine, "cooldown");

    if (!validate_routine_duration(id, "every", every, error) ||
        !validate_routine_duration(id, "cooldown", cooldown, error))
        return FALSE;

    if (clawt_routine_get_int(routine, "max_runs_per_day") < 0 ||
        clawt_routine_get_int(routine, "error_limit") < 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "routine %s: max_runs_per_day and error_limit "
                    "must not be negative", id);
        return FALSE;
    }

    if (clawt_routine_has_key(routine, "expires")) {
        const gchar *expires = clawt_routine_get_string(routine,
                                                        "expires");

        /* Blank is not set, as the runner reads it. */
        if (expires != NULL && *expires != '\0' &&
            !clawt_condition_parse_date(expires, NULL, NULL, NULL, NULL)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "routine %s: expires: must be YYYY-MM-DD", id);
            return FALSE;
        }
    }

    if (!conditional)
        return TRUE;

    {
        g_autoptr(GError) local = NULL;
        g_autoptr(ClawtCondition) tree = NULL;
        g_autoptr(GError) cron_error = NULL;
        g_autofree gchar *cron = NULL;

        tree = clawt_condition_from_routine(routine, &local);

        if (tree == NULL ||
            !clawt_condition_validate(tree, "when", &local)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "routine %s: %s", id,
                        local != NULL ? local->message
                                      : "when could not be read");
            return FALSE;
        }

        if (every != NULL && *every != '\0')
            return TRUE;

        cron = clawt_routine_get_cron(routine, &cron_error);

        if (cron == NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "routine %s: %s", id,
                        cron_error != NULL
                        ? cron_error->message
                        : "needs every or a schedule");
            return FALSE;
        }
    }

    return TRUE;
}

gboolean
clawt_routine_check_wakes(ClawtRoutine *routine, GError **error)
{
    g_autoptr(ClawtCondition) tree = NULL;
    g_autoptr(GError) local = NULL;
    const gchar *id = clawt_routine_get_id(routine);

    if (g_strcmp0(clawt_routine_get_string(routine, "kind"),
                  "conditional") != 0)
        return TRUE;

    if (!validate_routine_duration(id, "every",
                                   clawt_routine_get_string(routine, "every"),
                                   error))
        return FALSE;

    tree = clawt_condition_from_routine(routine, &local);

    if (tree != NULL)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                "routine %s: %s", id,
                local != NULL ? local->message
                              : "a conditional routine needs when");
    return FALSE;
}

/*
 * The schedule exactly as it is written, which clawt_routine_get_cron()
 * reads leniently for a file saved before this was refused.
 */
gboolean
clawt_routine_check_schedule(ClawtRoutine *routine, GError **error)
{
    g_autoptr(GError) local = NULL;
    g_autofree gchar *expression = clawt_cron_from_preset(
        clawt_routine_get_string(routine, "schedule"),
        clawt_routine_get_string(routine, "at"),
        clawt_routine_get_string(routine, "weekday"),
        clawt_routine_get_string(routine, "cron"), &local);

    if (local == NULL)
        return TRUE;

    g_propagate_error(error, g_steal_pointer(&local));
    return FALSE;
}

static gboolean
validate_conditional_routines(ClawtConfig *self, GError **error)
{
    guint i;

    for (i = 0; i < self->routines->len; i++)
        if (!clawt_routine_check(g_ptr_array_index(self->routines, i), error))
            return FALSE;

    return TRUE;
}

/*
 * orchestration.stuck.nudge_signals names stuck signals, and not every
 * one: a hung turn is a turn still running, which a message cannot
 * reach until it ends, and agents.runtime.turn_timeout_seconds is what
 * ends it.  Said here, where somebody asked whether the file is right;
 * the daemon also skips such an entry (daemon-stuck.c), so a file that
 * was never validated still nudges nobody about one.
 */
static gboolean
validate_stuck_nudges(ClawtConfig *self, GError **error)
{
    g_auto(GStrv) signals = clawt_config_get_string_list(
        self, "orchestration.stuck.nudge_signals");
    guint i;

    for (i = 0; signals != NULL && signals[i] != NULL; i++) {
        const gchar *nick = g_strstrip(signals[i]);

        if (g_strcmp0(nick, "hung_turn") == 0) {
            g_set_error_literal(error, CLAWT_ERROR,
                CLAWT_ERROR_CONFIG_INVALID,
                "orchestration.stuck.nudge_signals may not name hung_turn: "
                "that turn is still running, and "
                "agents.runtime.turn_timeout_seconds is what stops it");
            return FALSE;
        }

        if (g_strcmp0(nick, "orphaned") != 0 &&
            g_strcmp0(nick, "missed_handback") != 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "orchestration.stuck.nudge_signals: '%s' is not a "
                        "signal that nudges; use orphaned or "
                        "missed_handback", nick);
            return FALSE;
        }
    }

    if (clawt_config_get_int(self, "orchestration.stuck.max_nudges") < 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "orchestration.stuck.max_nudges must be 0 or "
                            "more");
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_config_validate_file(const gchar *path,
                          gboolean strict,
                          GPtrArray **warnings,
                          GError **error)
{
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(ClawtConfig) config = NULL;
	g_autofree gchar *resolved = NULL;
	guint i;

	g_return_val_if_fail(path != NULL, FALSE);

	if (warnings != NULL)
		*warnings = g_ptr_array_new_with_free_func(g_free);
	resolved = clawt_expand_path(path);
	parser = yaml_parser_new();
	yaml_parser_set_capture_comments(parser, TRUE);
	/* Read directly: probing existence first introduces a missing-file race. */
	if (!yaml_parser_load_from_file(parser, resolved, error)) {
		g_prefix_error(error, "%s: ", resolved);
		return FALSE;
	}
	config = config_from_parser(parser, resolved, error);
	if (config == NULL)
		return FALSE;
	if (warnings != NULL) {
		for (i = 0; i < config->warnings->len; i++)
			g_ptr_array_add(*warnings,
				g_strdup(g_ptr_array_index(config->warnings, i)));
	}
	if (!clawt_config_validate(config, error))
		return FALSE;
	if (strict && config->warnings->len > 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "strict validation rejected %u warning(s)",
		            config->warnings->len);
		return FALSE;
	}
	return TRUE;
}

gboolean
clawt_config_validate(ClawtConfig *self, GError **error)
{
    const gchar *socket_path;
	guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

	/*
	 * A mount of the runtime directory, of the display directory, or of
	 * any ancestor of either, puts daemon.sock, every agent socket, or
	 * every desktop's VNC password in the box.  The same sentences are
	 * warnings at load and on team.list; asked whether the file is
	 * right, it is not.
	 */
	{
		g_auto(GStrv) socket_warnings =
			clawt_mount_socket_exposure_warnings(self);

		if (socket_warnings != NULL && socket_warnings[0] != NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "%s", socket_warnings[0]);
			return FALSE;
		}
	}
	if (!validate_daily_limit(clawt_config_get_string(self,
		"orchestration.daily_fleet_budget_micros"),
		"orchestration.daily_fleet_budget_micros", error) ||
		!validate_daily_limit(clawt_config_get_string(self,
		"orchestration.daily_agent_budget_micros"),
		"orchestration.daily_agent_budget_micros", error))
		return FALSE;
	for (i = 0; i < self->agents->len; i++) {
		ClawtAgentConfig *agent = g_ptr_array_index(self->agents, i);
		g_autofree gchar *budget_key = g_strdup_printf(
			"agent %s daily_agent_budget_micros",
			clawt_agent_config_get_id(agent));
		g_autofree gchar *timeout_key = g_strdup_printf(
			"agent %s session.timeout_minutes",
			clawt_agent_config_get_id(agent));
		g_autofree gchar *max_sessions_key = g_strdup_printf(
			"agent %s session.max_sessions",
			clawt_agent_config_get_id(agent));
		if (!validate_daily_limit(clawt_agent_config_get_string(agent,
			"daily_agent_budget_micros"), budget_key, error))
			return FALSE;
		if (!validate_session_timeout_minutes(clawt_agent_config_get_int(agent,
			"session.timeout_minutes"), timeout_key, error))
			return FALSE;
		if (!validate_session_max_sessions(clawt_agent_config_get_int(agent,
			"session.max_sessions"), max_sessions_key, error))
			return FALSE;
		{
			static const gchar *const non_negative_keys[] = {
				"session.max_wait_queue_depth",
				"session.max_queue_wait_seconds",
				"session.max_parked",
				"session.max_age_minutes"
			};
			guint k;

			for (k = 0; k < G_N_ELEMENTS(non_negative_keys); k++) {
				g_autofree gchar *nn_key = g_strdup_printf("agent %s %s",
					clawt_agent_config_get_id(agent), non_negative_keys[k]);
				if (!validate_session_non_negative(
					clawt_agent_config_get_int(agent, non_negative_keys[k]),
					nn_key, error))
					return FALSE;
			}
		}
	}

	/*
	 * An unusable SELinux level shadows its agent at load, so the rest
	 * of the fleet starts.  Asked here, where somebody wants to know
	 * whether the file is right, it is an error: a level the daemon
	 * will refuse is not a file that is right.  The shared machines'
	 * entries too, since one nobody has joined yet has no agent to
	 * shadow.
	 */
	{
		g_autoptr(GPtrArray) computers = clawt_config_get_computer_ids(self);

		for (i = 0; i < self->agents->len; i++) {
			ClawtAgentConfig *agent = g_ptr_array_index(self->agents, i);
			g_autoptr(GError) why = NULL;

			if (!clawt_selinux_level_parse(clawt_agent_config_get_string(
					agent, CLAWT_SELINUX_LEVEL_KEY), NULL, &why)) {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
				            "agent %s: %s", clawt_agent_config_get_id(agent),
				            why->message);
				return FALSE;
			}

			/* computer.container.init: see agent_validate() for why */
			{
				const gchar *init = clawt_agent_config_get_string(
					agent, CLAWT_CONTAINER_INIT_KEY);

				if (init != NULL && !clawt_boolean_from_text(init, NULL)) {
					g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
					            "agent %s: %s: '%s' is not true or false",
					            clawt_agent_config_get_id(agent),
					            CLAWT_CONTAINER_INIT_KEY, init);
					return FALSE;
				}
			}
		}

		for (i = 0; i < computers->len; i++) {
			const gchar *id = g_ptr_array_index(computers, i);
			g_autoptr(GError) why = NULL;

			if (!clawt_selinux_level_parse(clawt_config_get_computer_string(
					self, id, "container.selinux_level"), NULL, &why)) {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
				            "computer %s: %s", id, why->message);
				return FALSE;
			}

			{
				const gchar *init = clawt_config_get_computer_string(
					self, id, "container.init");

				if (init != NULL && !clawt_boolean_from_text(init, NULL)) {
					g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
					            "computer %s: container.init: '%s' is not "
					            "true or false", id, init);
					return FALSE;
				}
			}
		}
	}

	/* The container limits, at all three levels: see above. */
	if (!validate_container_limits(self, error))
		return FALSE;

	/*
	 * A trigger that cannot act on any delivery is an error here, where
	 * somebody asked whether the file is right, and a warning at load,
	 * where one bad trigger must not stop the daemon starting the rest.
	 */
	for (i = 0; i < self->triggers->len; i++) {
		ClawtTrigger *trigger = g_ptr_array_index(self->triggers, i);
		g_autoptr(GError) local = NULL;

		if (!clawt_trigger_validate(trigger, &local)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "trigger '%s': %s", clawt_trigger_get_id(trigger),
			            local->message);
			return FALSE;
		}
	}

    socket_path = clawt_config_get_string(self, "daemon.socket");
    if (socket_path == NULL || *socket_path == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "daemon.socket must not be empty");
        return FALSE;
    }

    if (clawt_config_get_int(self, "orchestration.max_hops") < 1) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "orchestration.max_hops must be at least 1; "
                            "zero would stop agents talking to each other "
                            "at all");
        return FALSE;
    }

    if (!validate_conditional_routines(self, error))
        return FALSE;

    if (!validate_cost_tags(self, error))
        return FALSE;

    if (!validate_stuck_nudges(self, error))
        return FALSE;

    return TRUE;
}

const gchar *
clawt_config_get_string(ClawtConfig *self, const gchar *key)
{
    const gchar *value;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    g_return_val_if_fail(key != NULL, NULL);

    value = lookup_string(self->root, key);

    return (value != NULL) ? value : schema_default_for(key);
}

ClawtSecretRef *
clawt_config_get_secret(ClawtConfig *self, const gchar *key)
{
    YamlNode *node;
    ClawtSecretBackend default_backend;
    g_autoptr(GError) error = NULL;
    ClawtSecretRef *ref;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    g_return_val_if_fail(key != NULL, NULL);

    node = node_at_path(self->root, key, FALSE);
    if (node == NULL)
        return NULL;

    default_backend = (ClawtSecretBackend)
        clawt_config_get_enum(self, "secrets.default_backend");

    ref = clawt_secret_ref_parse(node, default_backend, &error);
    if (ref == NULL && error != NULL) {
        g_warning("%s: %s", key, error->message);
        return NULL;
    }

    return ref;
}

static void
collect_secret_refs(YamlNode *node, ClawtSecretBackend backend,
                    GPtrArray *refs)
{
    ClawtSecretRef *ref;
    guint i;

    if (node == NULL)
        return;

    switch (yaml_node_get_node_type(node)) {
    case YAML_NODE_MAPPING: {
        YamlMapping *mapping = yaml_node_get_mapping(node);

        for (i = 0; i < yaml_mapping_get_size(mapping); i++)
            collect_secret_refs(yaml_mapping_get_value(mapping, i), backend,
                                refs);
        break;
    }

    case YAML_NODE_SEQUENCE: {
        YamlSequence *sequence = yaml_node_get_sequence(node);

        for (i = 0; i < yaml_sequence_get_length(sequence); i++)
            collect_secret_refs(yaml_sequence_get_element(sequence, i),
                                backend, refs);
        return;
    }

    case YAML_NODE_SCALAR:
        break;

    case YAML_NODE_NULL:
        return;
    }

    /* Most of a file is not one, which is not an error here. */
    ref = clawt_secret_ref_parse(node, backend, NULL);
    if (ref != NULL)
        g_ptr_array_add(refs, ref);
}

GPtrArray *
clawt_config_get_secret_refs(ClawtConfig *self)
{
    GPtrArray *refs;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    refs = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_secret_ref_free);
    collect_secret_refs(self->root, (ClawtSecretBackend)
                        clawt_config_get_enum(self, "secrets.default_backend"),
                        refs);

    return refs;
}

gchar *
clawt_config_get_path_value(ClawtConfig *self, const gchar *key)
{
    return clawt_expand_path(clawt_config_get_string(self, key));
}

gchar *
clawt_config_call_models_dir(ClawtConfig *self)
{
    g_autofree gchar *state_dir = NULL;
    const gchar *named;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    named = clawt_config_get_string(self, "calls.models_dir");
    if (named != NULL && *named != '\0')
        return clawt_expand_path(named);
    state_dir = clawt_config_get_path_value(self, "daemon.state_dir");
    return g_build_filename(state_dir, "speech-models", NULL);
}

gboolean
clawt_config_get_boolean(ClawtConfig *self, const gchar *key)
{
    return string_to_boolean(clawt_config_get_string(self, key), FALSE);
}

gint64
clawt_config_get_int(ClawtConfig *self, const gchar *key)
{
    const gchar *value = clawt_config_get_string(self, key);

    return (value != NULL) ? g_ascii_strtoll(value, NULL, 10) : 0;
}

gboolean
clawt_config_get_port(ClawtConfig  *self,
                      const gchar  *key,
                      guint16      *port,
                      GError      **error)
{
    gint64 number;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(port != NULL, FALSE);

    number = clawt_config_get_int(self, key);

    if (number < 0 || number > G_MAXUINT16) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "%s is %" G_GINT64_FORMAT "; a port is 0 to 65535", key,
                    number);
        return FALSE;
    }

    *port = (guint16)number;
    return TRUE;
}

gdouble
clawt_config_get_double(ClawtConfig *self, const gchar *key)
{
    const gchar *value = clawt_config_get_string(self, key);

    return (value != NULL) ? g_ascii_strtod(value, NULL) : 0.0;
}

gint
clawt_config_get_enum(ClawtConfig *self, const gchar *key)
{
    const ClawtSchemaEntry *entry;
    const gchar *nick;
    gint value = 0;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), 0);

    entry = clawt_config_schema_lookup(key);
    if (entry == NULL || entry->enum_type == NULL)
        return 0;

    nick = clawt_config_get_string(self, key);
    if (nick != NULL && clawt_enum_from_nick(entry->enum_type(), nick, &value))
        return value;

    /*
     * A value the enum does not have falls back to the documented
     * default, exactly as an unset key does.
     *
     * Returning 0 was worse than returning nothing, because 0 is a real
     * value of each of these types and a perfectly ordinary one to
     * intend: a misspelt `restart` read as `never` and a misspelt
     * `overflow` as `block-sender`, with nothing anywhere saying so.
     * warn_unknown_keys() names it at load; this decides what the fleet
     * runs on, and the answer people can look up is the one in the
     * documentation.
     */
    if (entry->default_value != NULL &&
        clawt_enum_from_nick(entry->enum_type(), entry->default_value, &value))
        return value;

    return 0;
}

GStrv
clawt_config_get_string_list(ClawtConfig *self, const gchar *key)
{
    GStrv written;
    const gchar *fallback;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    written = node_to_strv(node_at_path(self->root, key, FALSE));

    if (written != NULL)
        return written;

    /*
     * A list falls back to the schema's default like every other type.
     *
     * clawt_agent_config_get_string_list() says above itself that it
     * "used not to, and it was the only getter that did not" -- and that
     * had stopped being true, because the fix was applied to the getter
     * somebody noticed rather than to the rule.  The fleet getter was
     * the remaining one, and it fed the only fleet list that declares a
     * default: orchestration.repeat_thresholds.  #ClawtRepeatWatch sets
     * "5,10,20" in its own init, clawt_daemon_turn_configure() runs at
     * every daemon start and passed NULL over it, and
     * clawt_repeat_watch_set_thresholds(NULL) empties the array -- so no
     * fleet that had not written the key by hand did any repeat
     * detection at all, while the schema, the generated config and the
     * docs all said 5, 10 and 20.
     *
     * Comma-separated in the table, which is the spelling the generator
     * renders from: one default, both readers.
     */
    fallback = schema_default_for(key);

    if (fallback == NULL)
        return NULL;

    return g_strsplit(fallback, ",", -1);
}

gboolean
clawt_config_has_key(ClawtConfig *self, const gchar *key)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    return node_at_path(self->root, key, FALSE) != NULL;
}

gboolean
clawt_config_set_string(ClawtConfig *self, const gchar *key,
                        const gchar *value)
{
    g_autoptr(YamlNode) node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    node = (value != NULL) ? yaml_node_new_string(value)
                           : yaml_node_new_null();

    return set_scalar(self->root, key, node, key);
}

/*
 * A top-level list key, such as `defaults.skills`.
 *
 * A setter has to dispatch on what the schema says a key is: writing a
 * list through clawt_config_set_string() is accepted, echoed back,
 * saved, and then read as the default, because node_to_strv() refuses a
 * scalar it did not expect. `computer.host.deny_paths` denied nothing
 * for exactly that reason, so a list key gets a setter that writes a
 * sequence.
 */
gboolean
clawt_config_set_string_list(ClawtConfig        *self,
                             const gchar        *key,
                             const gchar *const *values)
{
    g_autoptr(YamlNode) node = NULL;
    gsize i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    if (values == NULL || values[0] == NULL) {
        node = yaml_node_new_null();
    } else {
        /*
         * NULL rather than a fresh sequence: yaml_node_new_sequence()
         * takes its argument (transfer none) and refs it, so one made
         * here leaks this function's reference on every call.
         */
        node = yaml_node_new_sequence(NULL);

        for (i = 0; values[i] != NULL; i++)
            yaml_sequence_add_string_element(yaml_node_get_sequence(node),
                                             values[i]);
    }

    return set_scalar(self->root, key, node, key);
}

gboolean
clawt_config_set_boolean(ClawtConfig *self, const gchar *key, gboolean value)
{
    g_autoptr(YamlNode) node = yaml_node_new_boolean(value);

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    yaml_node_set_scalar_style(node, YAML_SCALAR_STYLE_PLAIN);

    return set_scalar(self->root, key, node, key);
}

gboolean
clawt_config_set_int(ClawtConfig *self, const gchar *key, gint64 value)
{
    g_autoptr(YamlNode) node = yaml_node_new_int(value);

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    yaml_node_set_scalar_style(node, YAML_SCALAR_STYLE_PLAIN);

    return set_scalar(self->root, key, node, key);
}

gboolean
clawt_config_unset(ClawtConfig *self, const gchar *key)
{
    g_autofree gchar *parent_path = NULL;
    YamlNode *parent;
    const gchar *leaf;
    gchar *last_dot;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    parent_path = g_strdup(key);
    last_dot = strrchr(parent_path, '.');

    if (last_dot != NULL) {
        *last_dot = '\0';
        leaf = last_dot + 1;
        parent = node_at_path(self->root, parent_path, FALSE);
    } else {
        leaf = key;
        parent = self->root;
    }

    if (parent == NULL ||
        yaml_node_get_node_type(parent) != YAML_NODE_MAPPING)
        return FALSE;

    return yaml_mapping_remove_member(yaml_node_get_mapping(parent), leaf);
}

GPtrArray *
clawt_config_get_agents(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    return self->agents;
}

ClawtAgentConfig *
clawt_config_get_agent(ClawtConfig *self, const gchar *id)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    if (id == NULL)
        return NULL;

    for (i = 0; i < self->agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(self->agents, i);

        if (g_strcmp0(agent->id, id) == 0)
            return agent;
    }

    return NULL;
}

gboolean
clawt_config_check_new_agent_id(ClawtConfig *self, const gchar *id,
                                GError **error)
{
    g_autoptr(GPtrArray) rooms = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    if (!clawt_is_valid_id(id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a usable agent id: ids may hold only "
                    "lowercase letters, digits, '-' and '_', and must not "
                    "start with punctuation",
                    id != NULL ? id : "");
        return FALSE;
    }

    if (clawt_agent_id_is_reserved(id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is reserved: it is a sender name clawtilla's own "
                    "routing keys on. Pick another id.", id);
        return FALSE;
    }

    if (clawt_config_get_agent(self, id) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "an agent called '%s' already exists", id);
        return FALSE;
    }

    /*
     * Nor a room's: every resolver tries a room first, so the room would
     * shadow the conversation with the agent.  The room manager refuses
     * the same pair the other way round.
     */
    rooms = clawt_config_get_rooms(self);

    for (i = 0; i < rooms->len; i++) {
        ClawtRoomSpec *spec = g_ptr_array_index(rooms, i);

        if (g_strcmp0(spec->id, id) != 0)
            continue;

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "'%s' is a room, and an agent of the same name could "
                    "not be talked to: its conversation would open on the "
                    "room. Pick another id.", id);
        return FALSE;
    }

    return TRUE;
}

ClawtAgentConfig *
clawt_config_add_agent(ClawtConfig *self, const gchar *id, GError **error)
{
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(YamlNode) id_node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    if (!clawt_config_check_new_agent_id(self, id, error))
        return NULL;

    entry = yaml_node_new_mapping(NULL);
    id_node = yaml_node_new_string(id);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), "id", id_node);

    if (!clawt_config_list_add(self->root, "agents", entry, error))
        return NULL;

    reload_agents(self);

    return clawt_config_get_agent(self, id);
}

/* ── Scratch agents (0.50.0) ─────────────────────────────────────── */

/*
 * Keys a scratch agent does not take from the agent it copies: its
 * identity, where it works, and every role in the fleet.  A copy that
 * kept `chief_of_staff`, a team or its reviewer would be a second
 * somebody, not a stand-in for a test.
 */
static const gchar *const SCRATCH_DROPPED[] = {
    "id", "name", "description", "workspace", "team", "team_role",
    "chief_of_staff", "review_by", "skills",
    NULL
};

/*
 * The mapping @key of @mapping, made empty first when absent or not a
 * mapping.
 *
 * Returns: (transfer none): the member's mapping
 */
static YamlMapping *
ensure_member_mapping(YamlMapping *mapping, const gchar *key)
{
    YamlNode *member = yaml_mapping_get_member(mapping, key);

    if (member == NULL || yaml_node_get_node_type(member) != YAML_NODE_MAPPING) {
        g_autoptr(YamlNode) fresh = yaml_node_new_mapping(NULL);

        yaml_mapping_set_member(mapping, key, fresh);
        member = yaml_mapping_get_member(mapping, key);
    }

    return yaml_node_get_mapping(member);
}

/*
 * Never starts with the daemon.
 *
 * An explicit false rather than a removed key, for two reasons that
 * both bit.  The key is `runtime.autostart`: the drop lists named a
 * top-level `autostart` the schema has never had, so they removed
 * nothing and a copy of an autostarting agent autostarted.  And an
 * absent key falls back to `defaults.autostart`, so removing the right
 * one would still start every copy in a fleet that defaults to on.
 */
static void
copy_never_autostarts(YamlMapping *mapping)
{
    yaml_mapping_set_string_member(ensure_member_mapping(mapping, "runtime"),
                                   "autostart", "false");
}

/*
 * A copy's container is its own, never the copied agent's.
 *
 * `container.name` copied made the copy adopt that agent's container:
 * recreated because the copy's mounts differ, taking whatever had been
 * installed in it, and then stopped or left holding the copy's mounts.
 * Without a name it is named for the copy's own id.  A distrobox's name is
 * the same thing under another key.
 *
 * With @throwaway it is also removed when the copy stops: nobody comes
 * back to a skill test's container, and one was left behind by every run.
 */
static void
copy_owns_its_container(YamlMapping *mapping, gboolean throwaway)
{
    static const gchar *const kinds[] = { "container", "distrobox" };
    YamlNode *computer = yaml_mapping_get_member(mapping, "computer");
    YamlMapping *machine;
    gsize i;

    if (computer != NULL &&
        yaml_node_get_node_type(computer) != YAML_NODE_MAPPING)
        return;

    machine = ensure_member_mapping(mapping, "computer");

    /* On a shared machine every other computer key is that machine's. */
    if (yaml_mapping_has_member(machine, "use"))
        return;

    for (i = 0; i < G_N_ELEMENTS(kinds); i++) {
        YamlNode *box = yaml_mapping_get_member(machine, kinds[i]);

        if (box != NULL && yaml_node_get_node_type(box) == YAML_NODE_MAPPING &&
            yaml_mapping_has_member(yaml_node_get_mapping(box), "name"))
            yaml_mapping_remove_member(yaml_node_get_mapping(box), "name");

        if (throwaway)
            yaml_mapping_set_string_member(
                ensure_member_mapping(machine, kinds[i]), "keep", "false");
    }
}

ClawtAgentConfig *
clawt_config_add_scratch_agent(ClawtConfig  *self,
                               const gchar  *id,
                               const gchar  *from_id,
                               const gchar  *skill,
                               const gchar  *workspace,
                               GError      **error)
{
    ClawtAgentConfig *from;
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(YamlNode) skills = NULL;
    g_autoptr(YamlNode) skill_node = NULL;
    YamlMapping *mapping;
    gchar *name;
    gsize i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    g_return_val_if_fail(id != NULL && from_id != NULL, NULL);
    g_return_val_if_fail(skill != NULL && workspace != NULL, NULL);

    if (!clawt_is_valid_id(id) || clawt_config_get_agent(self, id) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "'%s' cannot be a scratch agent: the id is taken or "
                    "not usable", id);
        return NULL;
    }

    from = clawt_config_get_agent(self, from_id);
    if (from == NULL || from->node == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "no agent '%s' to copy a scratch agent from", from_id);
        return NULL;
    }

    /* A copy of how the agent runs: its runtime, model and limits. */
    entry = yaml_node_copy(from->node);
    mapping = yaml_node_get_mapping(entry);
    for (i = 0; SCRATCH_DROPPED[i] != NULL; i++)
        if (yaml_mapping_has_member(mapping, SCRATCH_DROPPED[i]))
            yaml_mapping_remove_member(mapping, SCRATCH_DROPPED[i]);
    copy_never_autostarts(mapping);
    copy_owns_its_container(mapping, TRUE);

    yaml_mapping_set_string_member(mapping, "id", id);
    name = g_strdup_printf("Skill test of %s (as %s)", skill, from_id);
    yaml_mapping_set_string_member(mapping, "name", name);
    g_free(name);
    yaml_mapping_set_string_member(mapping, "workspace", workspace);
    /* what it copied, so a reload can copy it again */
    yaml_mapping_set_string_member(mapping, "scratch_from", from_id);

    /* The one skill under test, and no other. */
    skills = yaml_node_new_sequence(NULL);
    skill_node = yaml_node_new_string(skill);
    yaml_sequence_add_element(yaml_node_get_sequence(skills), skill_node);
    yaml_mapping_set_member(mapping, "skills", skills);

    if (self->scratch == NULL)
        self->scratch = yaml_node_new_sequence(NULL);
    yaml_sequence_add_element(yaml_node_get_sequence(self->scratch), entry);

    reload_agents(self);

    return clawt_config_get_agent(self, id);
}

/* ── Rehearsal copies (VENTURE #148) ─────────────────────────────── */

/*
 * What a rehearsal's copy does not take from the live agent.  Its
 * identity and where it works, as any scratch agent; and every way it
 * could reach somebody: its integrations (a Matrix or email channel
 * would answer real people), the integration broker's server, the
 * libreclaw escape hatch (which can configure a channel of its own),
 * its browser profile, its reach into linked fleets, and the reviewer
 * of its work, who is a live agent.  Its roles, team and skills stay:
 * a chief's copy must still be able to delegate, and the rehearsal is
 * of the agent as it is.
 */
static const gchar *const REHEARSAL_DROPPED[] = {
    "id", "name", "description", "workspace", "review_by", "integrations",
    "broker_server", "libreclaw", "browser", "federation_reach",
    "federation_may_reach",
    /*
     * Fix-check of #148: a crosstalk summary of a copy's exchange is
     * written into the operator's chat, as the live fleet's news.
     */
    "crosstalk_summary", "crosstalk_summary_to",
    NULL
};

/* `member` of @mapping, a mapping made empty first when absent. */
static YamlMapping *
rehearsal_section(YamlMapping *mapping, const gchar *member)
{
    return ensure_member_mapping(mapping, member);
}

ClawtAgentConfig *
clawt_config_add_rehearsal_agent(ClawtConfig  *self,
                                 const gchar  *id,
                                 const gchar  *from_id,
                                 const gchar  *rehearsal_id,
                                 const gchar  *workspace,
                                 const gchar  *computer,
                                 GError      **error)
{
    ClawtAgentConfig *from;
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(GPtrArray) mounts = NULL;
    YamlMapping *mapping;
    YamlMapping *runtime;
    YamlMapping *machine;
    gchar *name;
    gsize i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    g_return_val_if_fail(id != NULL && from_id != NULL, NULL);
    g_return_val_if_fail(rehearsal_id != NULL && workspace != NULL, NULL);
    g_return_val_if_fail(computer != NULL, NULL);

    if (!clawt_is_valid_id(id) || clawt_config_get_agent(self, id) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "'%s' cannot be a rehearsal's copy: the id is taken or "
                    "not usable", id);
        return NULL;
    }

    from = clawt_config_get_agent(self, from_id);
    if (from == NULL || from->node == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "no agent '%s' to rehearse", from_id);
        return NULL;
    }

    /* The mounts as the live agent has them, read before the copy. */
    mounts = clawt_agent_config_get_mounts(from);

    entry = yaml_node_copy(from->node);
    mapping = yaml_node_get_mapping(entry);
    for (i = 0; REHEARSAL_DROPPED[i] != NULL; i++)
        if (yaml_mapping_has_member(mapping, REHEARSAL_DROPPED[i]))
            yaml_mapping_remove_member(mapping, REHEARSAL_DROPPED[i]);
    copy_never_autostarts(mapping);

    yaml_mapping_set_string_member(mapping, "id", id);
    name = g_strdup_printf("Rehearsal copy of %s (%s)", from_id,
                           rehearsal_id);
    yaml_mapping_set_string_member(mapping, "name", name);
    g_free(name);
    yaml_mapping_set_string_member(mapping, "workspace", workspace);

    /* What it is, so a reload and every judgement can tell. */
    yaml_mapping_set_string_member(mapping, "scratch_from", from_id);
    yaml_mapping_set_string_member(mapping, "rehearsal_id", rehearsal_id);
    yaml_mapping_set_string_member(mapping, "rehearsal_of", from_id);

    /*
     * Confined, always: its own Bash and edits run for real, so they run
     * in a bubblewrap box on the cloned workspace, on a network that
     * reaches nothing but its model provider (the egress gate is told
     * so when the copy starts).  Asked for here and checked again at
     * start; a copy is never run unconfined instead.
     */
    runtime = rehearsal_section(mapping, "runtime");
    yaml_mapping_set_string_member(runtime, "confine", "bwrap");
    yaml_mapping_set_string_member(runtime, "network", "gated");

    /*
     * Its memories are its own (fix-check of #148).  clawtilla_memory_add
     * runs for real in a rehearsal, and an agent whose `memories.scope`
     * is `team` or `fleet` writes to the store every live agent of that
     * team or fleet reads back as its own conclusions: a plant that
     * outlives the rehearsal.  The copy's own store is a copy of the
     * live agent's, made at the start; shared memories it can still
     * search, through the live scopes' read side.
     */
    {
        YamlMapping *memories = rehearsal_section(mapping, "memories");

        yaml_mapping_set_string_member(memories, "scope", "agent");
    }

    /*
     * The computer the rehearsal decided on, and nothing it could share
     * with the live fleet: no shared machine, no exchange directory, no
     * fleet defaults, and every mount the live agent had rebound
     * read-only onto the same source -- the originals can be read and
     * never written.
     */
    machine = rehearsal_section(mapping, "computer");
    if (yaml_mapping_has_member(machine, "use"))
        yaml_mapping_remove_member(machine, "use");
    yaml_mapping_set_string_member(machine, "type", computer);
    yaml_mapping_set_string_member(machine, "exchange", "false");
    yaml_mapping_set_string_member(machine, "default_mounts", "false");
    if (yaml_mapping_has_member(machine, "desktop"))
        yaml_mapping_remove_member(machine, "desktop");
    if (yaml_mapping_has_member(machine, "mounts"))
        yaml_mapping_remove_member(machine, "mounts");

    /*
     * A container copy gets a fresh container, never the live one: the
     * live agent's `container.name` would make the copy adopt the live
     * agent's container -- and stopping the copy would stop it, or with
     * keep off remove it.  Without a name, the container is named for
     * the copy's own id; it is made only on first use, and removed when
     * the copy stops.
     */
    if (g_strcmp0(computer, "container") == 0) {
        YamlMapping *box = rehearsal_section(machine, "container");

        if (yaml_mapping_has_member(box, "name"))
            yaml_mapping_remove_member(box, "name");
        yaml_mapping_set_string_member(box, "keep", "false");
        yaml_mapping_set_string_member(machine, "start", "on_first_use");
    } else if (yaml_mapping_has_member(machine, "container")) {
        yaml_mapping_remove_member(machine, "container");
    }

    if (mounts != NULL && mounts->len > 0) {
        g_autoptr(YamlNode) list = yaml_node_new_sequence(NULL);

        g_autoptr(GEnumClass) type_class = NULL;

        for (i = 0; i < mounts->len; i++) {
            ClawtMount *mount = g_ptr_array_index(mounts, i);
            g_autoptr(YamlNode) item = NULL;
            YamlMapping *one;
            ClawtMountType type;
            GEnumValue *type_value;

            /*
             * Not a mount that holds the CLI's login (fix-check of
             * #148): the home directory, ~/.claude, or anything in it.
             * The copy's box binds a private login of its own, and its
             * computer would show the live one -- the credential, the
             * history -- to clawtilla_computer_exec.
             */
            type = clawt_mount_get_mount_type(mount);
            if (type != CLAWT_MOUNT_VOLUME && type != CLAWT_MOUNT_TMPFS &&
                clawt_agent_confine_path_holds_login(from,
                    clawt_mount_get_source(mount)))
                continue;

            item = yaml_node_new_mapping(NULL);
            one = yaml_node_get_mapping(item);

            /*
             * The type, kept (security review of #148, round 3): without
             * it a named volume read back as a bind of its name -- a
             * relative host path -- and a tmpfs as a bind of nothing.
             */
            if (type == CLAWT_MOUNT_VOLUME || type == CLAWT_MOUNT_TMPFS) {
                if (type_class == NULL)
                    type_class = g_type_class_ref(clawt_mount_type_get_type());
                type_value = g_enum_get_value(type_class, (gint)type);
                if (type_value != NULL)
                    yaml_mapping_set_string_member(one, "type",
                                                   type_value->value_nick);
            }
            if (type == CLAWT_MOUNT_TMPFS &&
                clawt_mount_get_size(mount) != NULL)
                yaml_mapping_set_string_member(one, "size",
                                               clawt_mount_get_size(mount));

            if (clawt_mount_get_source(mount) != NULL)
                yaml_mapping_set_string_member(one, "source",
                                               clawt_mount_get_source(mount));
            yaml_mapping_set_string_member(one, "target",
                                           clawt_mount_get_target(mount));
            /*
             * Read-only, except a tmpfs: it is the copy's own empty
             * memory, shared with nobody, so it keeps the live mode.
             */
            yaml_mapping_set_string_member(one, "mode",
                (type == CLAWT_MOUNT_TMPFS &&
                 clawt_mount_get_mode(mount) == CLAWT_MOUNT_MODE_RW)
                    ? "rw" : "ro");
            yaml_sequence_add_element(yaml_node_get_sequence(list), item);
        }

        yaml_mapping_set_member(machine, "mounts", list);
    }

    if (self->scratch == NULL)
        self->scratch = yaml_node_new_sequence(NULL);
    yaml_sequence_add_element(yaml_node_get_sequence(self->scratch), entry);

    reload_agents(self);

    return clawt_config_get_agent(self, id);
}

gboolean
clawt_config_adopt_scratch_agent(ClawtConfig      *self,
                                 ClawtAgentConfig *agent)
{
    g_autoptr(YamlNode) entry = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(agent != NULL, FALSE);

    if (agent->node == NULL ||
        clawt_config_get_agent(self, clawt_agent_config_get_id(agent)) != NULL)
        return FALSE;

    entry = yaml_node_copy(agent->node);
    if (self->scratch == NULL)
        self->scratch = yaml_node_new_sequence(NULL);
    yaml_sequence_add_element(yaml_node_get_sequence(self->scratch), entry);
    reload_agents(self);

    return TRUE;
}

const gchar *
clawt_agent_config_get_rehearsal_id(ClawtAgentConfig *agent)
{
    g_return_val_if_fail(agent != NULL, NULL);

    /* Only a scratch agent can be one: a file agent cannot claim it. */
    if (!clawt_agent_config_is_scratch(agent))
        return NULL;

    return member_string(yaml_node_get_mapping(agent->node), "rehearsal_id");
}

gboolean
clawt_config_remove_scratch_agent(ClawtConfig *self, const gchar *id)
{
    YamlSequence *sequence;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    if (self->scratch == NULL)
        return FALSE;

    sequence = yaml_node_get_sequence(self->scratch);

    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "id"),
                      id) != 0)
            continue;

        yaml_sequence_remove_element(sequence, i);
        reload_agents(self);
        return TRUE;
    }

    return FALSE;
}

gboolean
clawt_agent_config_is_scratch(ClawtAgentConfig *agent)
{
    YamlSequence *sequence;
    guint i;

    g_return_val_if_fail(agent != NULL, FALSE);

    if (AGENT_OWNER(agent) == NULL || AGENT_OWNER(agent)->scratch == NULL)
        return FALSE;

    sequence = yaml_node_get_sequence(AGENT_OWNER(agent)->scratch);
    for (i = 0; i < yaml_sequence_get_length(sequence); i++)
        if (yaml_sequence_get_element(sequence, i) == agent->node)
            return TRUE;

    return FALSE;
}

/* ── Ephemeral agents (0.55.0) ───────────────────────────────────── */

/*
 * Keys an ephemeral agent does not take from its parent: who the parent
 * is, where it works, every role in the fleet, and anything that is an
 * identity on another service -- a Matrix account or a mail login copied
 * would be two agents answering as one person.
 */
static const gchar *const EPHEMERAL_DROPPED[] = {
    "id", "name", "description", "workspace", "team", "team_role",
    "chief_of_staff", "review_by", "integrations", "channels",
    "routines", "face", "color", "avatar", "persona", "projects",
    NULL
};

/*
 * What the libreclaw passthrough holds that is the parent's own duty
 * rather than how it runs -- the passthrough's spelling of what
 * EPHEMERAL_DROPPED drops as `routines` and `channels`.  `hooks` loses
 * only `session_start`, the parent's startup steps: every other hook
 * point (`guardian`, `pre_prompt`, ...) may be a restriction, and a
 * helper is never more than its parent.
 */
static const gchar *const EPHEMERAL_LIBRECLAW_DROPPED[] = {
    "cron", "heartbeat", "channels",
    NULL
};

/*
 * Takes away what a helper must not have, whatever its entry says.
 *
 * Applied to a fresh copy at spawn *and* to every entry read back from
 * the store, so a helper saved by a release that kept these is put
 * right on the next start rather than carrying them for as long as it
 * lives.
 *
 *  - It never starts with the daemon (copy_never_autostarts()); one
 *    that was running across a planned restart is brought back by the
 *    hold like any other agent.
 *  - It never shares the parent's machine.  `computer.use` makes every
 *    other computer.* key read from the shared entry, so the type the
 *    spawn chose was shadowed and a helper of a parent on a shared
 *    container ran in that container -- the parent's machine, files and
 *    setup -- where docs/ephemeral-agents.org promises it none, or a
 *    container of its own.  A shared machine is never `host` (that is
 *    refused), so `none` is the most a helper could have had by
 *    default; the spawn sets `container` over it when one is asked for
 *    and allowed.
 *  - Nor the parent's own container (copy_owns_its_container(),
 *    VENTURE #1001).
 *  - It never runs the parent's startup steps, schedule or channels
 *    from the libreclaw passthrough (EPHEMERAL_LIBRECLAW_DROPPED).
 */
static void
ephemeral_strip_inherited(YamlMapping *mapping)
{
    YamlNode *computer;
    YamlNode *libreclaw;
    gsize i;

    copy_never_autostarts(mapping);

    computer = yaml_mapping_get_member(mapping, "computer");
    if (computer != NULL &&
        yaml_node_get_node_type(computer) == YAML_NODE_MAPPING &&
        yaml_mapping_has_member(yaml_node_get_mapping(computer), "use")) {
        g_autoptr(YamlNode) own = yaml_node_new_mapping(NULL);

        yaml_mapping_set_string_member(yaml_node_get_mapping(own), "type",
                                       "none");
        yaml_mapping_set_member(mapping, "computer", own);
    } else if (computer != NULL) {
        copy_owns_its_container(mapping, FALSE);
    }

    libreclaw = yaml_mapping_get_member(mapping, "libreclaw");
    if (libreclaw != NULL &&
        yaml_node_get_node_type(libreclaw) == YAML_NODE_MAPPING) {
        YamlMapping *passthrough = yaml_node_get_mapping(libreclaw);
        YamlNode *hooks;

        for (i = 0; EPHEMERAL_LIBRECLAW_DROPPED[i] != NULL; i++)
            if (yaml_mapping_has_member(passthrough,
                                        EPHEMERAL_LIBRECLAW_DROPPED[i]))
                yaml_mapping_remove_member(passthrough,
                                           EPHEMERAL_LIBRECLAW_DROPPED[i]);

        hooks = yaml_mapping_get_member(passthrough, "hooks");
        if (hooks != NULL &&
            yaml_node_get_node_type(hooks) == YAML_NODE_MAPPING &&
            yaml_mapping_has_member(yaml_node_get_mapping(hooks),
                                    "session_start"))
            yaml_mapping_remove_member(yaml_node_get_mapping(hooks),
                                       "session_start");
    }
}

/* An entry from the store or from a spawn, checked and appended. */
static ClawtAgentConfig *
add_ephemeral_node(ClawtConfig *self, YamlNode *entry, GError **error)
{
    const gchar *id;
    g_autoptr(YamlNode) copy = NULL;

    if (entry == NULL || yaml_node_get_node_type(entry) != YAML_NODE_MAPPING) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "an ephemeral agent is a mapping");
        return NULL;
    }
    id = member_string(yaml_node_get_mapping(entry), "id");
    if (!clawt_is_valid_id(id) || clawt_agent_id_is_reserved(id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' cannot be an agent's id", id != NULL ? id : "");
        return NULL;
    }
    if (clawt_config_get_agent(self, id) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "an agent called '%s' already exists", id);
        return NULL;
    }

    copy = yaml_node_copy(entry);
    ephemeral_strip_inherited(yaml_node_get_mapping(copy));
    if (self->ephemeral == NULL)
        self->ephemeral = yaml_node_new_sequence(NULL);
    yaml_sequence_add_element(yaml_node_get_sequence(self->ephemeral), copy);

    reload_agents(self);
    return clawt_config_get_agent(self, id);
}

ClawtAgentConfig *
clawt_config_add_ephemeral_agent(ClawtConfig  *self,
                                 const gchar  *id,
                                 const gchar  *from_id,
                                 GError      **error)
{
    ClawtAgentConfig *from;
    g_autoptr(YamlNode) entry = NULL;
    YamlMapping *mapping;
    YamlNode *tools;
    gsize i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    g_return_val_if_fail(id != NULL && from_id != NULL, NULL);

    from = clawt_config_get_agent(self, from_id);
    if (from == NULL || from->node == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "no agent '%s' to copy an ephemeral agent from", from_id);
        return NULL;
    }

    entry = yaml_node_copy(from->node);
    mapping = yaml_node_get_mapping(entry);
    for (i = 0; EPHEMERAL_DROPPED[i] != NULL; i++)
        if (yaml_mapping_has_member(mapping, EPHEMERAL_DROPPED[i]))
            yaml_mapping_remove_member(mapping, EPHEMERAL_DROPPED[i]);
    /* the parent's own ephemeral fields, if it is one, are not inherited */
    {
        GList *names = yaml_mapping_get_members(mapping);
        GList *l;

        /* Copied: removing a member frees the name it was listed by. */
        for (l = names; l != NULL; l = l->next)
            if (g_str_has_prefix(l->data, "ephemeral_")) {
                g_autofree gchar *name = g_strdup(l->data);

                yaml_mapping_remove_member(mapping, name);
            }
        g_list_free(names);
    }
    yaml_mapping_set_string_member(mapping, "id", id);

    /* never a way to make more agents, whatever the parent may do */
    tools = yaml_mapping_get_member(mapping, "tools");
    if (tools == NULL || yaml_node_get_node_type(tools) != YAML_NODE_MAPPING) {
        g_autoptr(YamlNode) fresh = yaml_node_new_mapping(NULL);

        yaml_mapping_set_member(mapping, "tools", fresh);
        tools = yaml_mapping_get_member(mapping, "tools");
    }
    yaml_mapping_set_string_member(yaml_node_get_mapping(tools), "ephemeral", "false");
    yaml_mapping_set_string_member(yaml_node_get_mapping(tools), "manage_fleet", "false");

    return add_ephemeral_node(self, entry, error);
}

gboolean
clawt_config_remove_ephemeral_agent(ClawtConfig *self, const gchar *id)
{
    YamlSequence *sequence;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    if (self->ephemeral == NULL || id == NULL)
        return FALSE;

    sequence = yaml_node_get_sequence(self->ephemeral);
    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "id"), id) != 0)
            continue;
        yaml_sequence_remove_element(sequence, i);
        reload_agents(self);
        return TRUE;
    }
    return FALSE;
}

gboolean
clawt_agent_config_is_ephemeral(ClawtAgentConfig *agent)
{
    YamlSequence *sequence;
    guint i;

    g_return_val_if_fail(agent != NULL, FALSE);

    if (AGENT_OWNER(agent) == NULL || AGENT_OWNER(agent)->ephemeral == NULL)
        return FALSE;

    sequence = yaml_node_get_sequence(AGENT_OWNER(agent)->ephemeral);
    for (i = 0; i < yaml_sequence_get_length(sequence); i++)
        if (yaml_sequence_get_element(sequence, i) == agent->node)
            return TRUE;
    return FALSE;
}

const gchar *
clawt_agent_config_get_ephemeral_string(ClawtAgentConfig *agent,
                                        const gchar      *field)
{
    g_autofree gchar *key = NULL;

    g_return_val_if_fail(agent != NULL, NULL);
    g_return_val_if_fail(field != NULL, NULL);

    /* only on an ephemeral agent: a file agent with the key is not one */
    if (!clawt_agent_config_is_ephemeral(agent))
        return NULL;
    key = g_strdup_printf("ephemeral_%s", field);
    return member_string(yaml_node_get_mapping(agent->node), key);
}

gboolean
clawt_agent_config_set_ephemeral_string(ClawtAgentConfig *agent,
                                        const gchar      *field,
                                        const gchar      *value)
{
    g_autofree gchar *key = NULL;
    YamlMapping *mapping;

    g_return_val_if_fail(agent != NULL, FALSE);
    g_return_val_if_fail(field != NULL, FALSE);

    if (!clawt_agent_config_is_ephemeral(agent))
        return FALSE;
    key = g_strdup_printf("ephemeral_%s", field);
    mapping = yaml_node_get_mapping(agent->node);
    if (value == NULL)
        yaml_mapping_remove_member(mapping, key);
    else
        yaml_mapping_set_string_member(mapping, key, value);
    return TRUE;
}

gchar *
clawt_config_ephemeral_to_string(ClawtConfig *self)
{
    g_autoptr(YamlGenerator) generator = NULL;
    g_autoptr(YamlNode) root = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    root = yaml_node_new_mapping(NULL);
    if (self->ephemeral != NULL)
        yaml_mapping_set_member(yaml_node_get_mapping(root), "ephemeral",
                                self->ephemeral);
    generator = yaml_generator_new();
    yaml_generator_set_root(generator, root);
    return yaml_generator_to_data(generator, NULL, NULL);
}

guint
clawt_config_ephemeral_load(ClawtConfig  *self,
                            const gchar  *yaml,
                            GPtrArray    *skipped)
{
    g_autoptr(YamlParser) parser = NULL;
    g_autoptr(GError) error = NULL;
    YamlNode *root;
    YamlNode *list;
    YamlSequence *sequence;
    guint added = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), 0);

    if (yaml == NULL)
        return 0;

    parser = yaml_parser_new();
    if (!yaml_parser_load_from_data(parser, yaml, -1, &error)) {
        if (skipped != NULL)
            g_ptr_array_add(skipped, g_strdup_printf("the store is not YAML: %s",
                                                     error->message));
        return 0;
    }
    root = yaml_parser_get_root(parser);
    if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
        return 0;
    list = yaml_mapping_get_member(yaml_node_get_mapping(root), "ephemeral");
    if (list == NULL || yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
        return 0;

    sequence = yaml_node_get_sequence(list);
    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        g_autoptr(GError) entry_error = NULL;

        /* one bad entry is reported and skipped, not the whole store */
        if (add_ephemeral_node(self, yaml_sequence_get_element(sequence, i),
                               &entry_error) != NULL)
            added++;
        else if (skipped != NULL)
            g_ptr_array_add(skipped, g_strdup(entry_error != NULL
                                              ? entry_error->message
                                              : "an entry was not an agent"));
    }
    return added;
}

/* ── Rooms, as the config holds them ─────────────────────────────── */

/*
 * The `rooms:` entry with this id, or %NULL.
 *
 * Returns: (transfer none) (nullable): the mapping node
 */
static YamlNode *
room_entry(ClawtConfig *self, const gchar *id)
{
    YamlNode *rooms_node;
    YamlSequence *sequence;
    guint i;
    guint length;

    rooms_node = node_at_path(self->root, "rooms", FALSE);

    if (rooms_node == NULL ||
        yaml_node_get_node_type(rooms_node) != YAML_NODE_SEQUENCE)
        return NULL;

    sequence = yaml_node_get_sequence(rooms_node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "id"),
                      id) == 0)
            return element;
    }

    return NULL;
}

gboolean
clawt_config_add_room(ClawtConfig  *self,
                      const gchar  *id,
                      const gchar  *name,
                      const gchar  *members,
                      GError      **error)
{
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(YamlNode) id_node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    /*
     * The same validation the room manager applies, here as well.
     *
     * Not because one of them is redundant: this writes a file and that
     * builds the live object, and a room accepted into `clawtilla.yaml`
     * that the manager will refuse at the next start is a config that
     * looks saved and does nothing.  Never accept a value the same
     * daemon can already prove it will refuse later.
     */
    if (!clawt_is_valid_id(id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a usable room id: ids may hold only "
                    "lowercase letters, digits, '-' and '_', and must not "
                    "start with punctuation", id != NULL ? id : "");
        return FALSE;
    }

    if (clawt_agent_id_is_reserved(id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is a sender name clawtilla's own routing keys "
                    "on, so it cannot also be a room", id);
        return FALSE;
    }

    if (clawt_config_get_agent(self, id) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "'%s' is an agent, and a room of the same name would "
                    "hide your conversation with it -- pick another name",
                    id);
        return FALSE;
    }

    if (room_entry(self, id) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "there is already a room called '%s'", id);
        return FALSE;
    }

    entry = yaml_node_new_mapping(NULL);
    id_node = yaml_node_new_string(id);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), "id", id_node);

    if (!clawt_config_list_add(self->root, "rooms", entry, error))
        return FALSE;

    if (name != NULL && *name != '\0')
        clawt_config_set_room_string(self, id, "name", name);

    if (members != NULL)
        clawt_config_set_room_members(self, id, members);

    return TRUE;
}

gboolean
clawt_config_remove_room(ClawtConfig *self, const gchar *id)
{
    YamlNode *rooms_node;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    rooms_node = node_at_path(self->root, "rooms", FALSE);

    if (rooms_node == NULL ||
        yaml_node_get_node_type(rooms_node) != YAML_NODE_SEQUENCE)
        return FALSE;

    sequence = yaml_node_get_sequence(rooms_node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "id"),
                      id) != 0)
            continue;

        yaml_sequence_remove_element(sequence, i);
        return TRUE;
    }

    return FALSE;
}

gboolean
clawt_config_set_room_string(ClawtConfig *self,
                             const gchar *id,
                             const gchar *key,
                             const gchar *value)
{
    YamlNode *entry;
    g_autoptr(YamlNode) node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    entry = room_entry(self, id);

    if (entry == NULL || key == NULL)
        return FALSE;

    if (value == NULL) {
        yaml_mapping_remove_member(yaml_node_get_mapping(entry), key);
        return TRUE;
    }

    node = yaml_node_new_string(value);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), key, node);

    return TRUE;
}

gboolean
clawt_config_set_room_members(ClawtConfig *self,
                              const gchar *id,
                              const gchar *members)
{
    YamlNode *entry;
    g_autoptr(YamlNode) list = NULL;
    g_auto(GStrv) parts = NULL;
    gsize i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    entry = room_entry(self, id);

    if (entry == NULL)
        return FALSE;

    /*
     * Written as a sequence, because that is what the reader expects.
     *
     * A list written as a scalar is accepted, echoed back and read as
     * the default -- which for members means a room with nobody in it,
     * reported as saved.
     */
    list = yaml_node_new_sequence(NULL);
    parts = g_strsplit(members != NULL ? members : "", ",", -1);

    for (i = 0; parts[i] != NULL; i++) {
        const gchar *member = g_strstrip(parts[i]);
        g_autoptr(YamlNode) node = NULL;

        if (*member == '\0')
            continue;

        node = yaml_node_new_string(member);
        yaml_sequence_add_element(yaml_node_get_sequence(list), node);
    }

    yaml_mapping_set_member(yaml_node_get_mapping(entry), "members", list);

    return TRUE;
}

gboolean
clawt_config_set_room_boolean(ClawtConfig *self,
                              const gchar *id,
                              const gchar *key,
                              gboolean     value)
{
    YamlNode *entry;
    g_autoptr(YamlNode) node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    entry = room_entry(self, id);

    if (entry == NULL || key == NULL)
        return FALSE;

    node = yaml_node_new_boolean(value);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), key, node);

    return TRUE;
}

gboolean
clawt_config_set_room_int(ClawtConfig *self,
                          const gchar *id,
                          const gchar *key,
                          gint64       value)
{
    YamlNode *entry;
    g_autoptr(YamlNode) node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    entry = room_entry(self, id);

    if (entry == NULL || key == NULL)
        return FALSE;

    node = yaml_node_new_int(value);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), key, node);

    return TRUE;
}

gboolean
clawt_config_remove_agent(ClawtConfig *self, const gchar *id)
{
    YamlNode *agents_node;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    agents_node = node_at_path(self->root, "agents", FALSE);
    if (agents_node == NULL ||
        yaml_node_get_node_type(agents_node) != YAML_NODE_SEQUENCE)
        return FALSE;

    sequence = yaml_node_get_sequence(agents_node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        const gchar *element_id;

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        element_id = member_string(yaml_node_get_mapping(element), "id");

        if (g_strcmp0(element_id, id) != 0)
            continue;

        yaml_sequence_remove_element(sequence, i);
        reload_agents(self);
        return TRUE;
    }

    return FALSE;
}

/*
 * One scalar naming agents, made to name @to where it named @from.  Three
 * spellings, and no two can be confused, since an id holds neither a
 * comma nor a colon: an id; ids with commas between them
 * (`memories.readers`); and the id of a room that is the agent's own, as
 * `triggers.room` may be (`dm:kudu:user`).
 */
static gboolean
rename_scalar(YamlNode *node, const gchar *from, const gchar *to)
{
    const gchar *value = yaml_node_get_string(node);
    g_autofree gchar *room = NULL;
    g_auto(GStrv) ids = NULL;
    gboolean changed = FALSE;
    guint i;

    if (value == NULL)
        return FALSE;

    if (strcmp(value, from) == 0) {
        yaml_node_set_string(node, to);
        return TRUE;
    }

    room = clawt_room_id_rename_agent(value, from, to);

    if (room != NULL) {
        yaml_node_set_string(node, room);
        return TRUE;
    }

    if (strchr(value, ',') == NULL)
        return FALSE;

    ids = g_strsplit(value, ",", -1);

    for (i = 0; ids[i] != NULL; i++) {
        if (g_strcmp0(g_strstrip(ids[i]), from) != 0)
            continue;

        g_free(ids[i]);
        ids[i] = g_strdup(to);
        changed = TRUE;
    }

    if (changed) {
        g_autofree gchar *joined = g_strjoinv(", ", ids);

        yaml_node_set_string(node, joined);
    }

    return changed;
}

/*
 * A block whose keys are agent ids, the block under @from put under @to.
 *
 * One already there belongs to no agent -- the new id was checked free --
 * so the agent's own settings replace it rather than being lost to it.
 */
static guint
rename_member(YamlMapping *mapping, const gchar *from, const gchar *to)
{
    g_autoptr(YamlNode) block = yaml_mapping_dup_member(mapping, from);

    if (block == NULL)
        return 0;

    yaml_mapping_remove_member(mapping, from);
    yaml_mapping_set_member(mapping, to, block);
    return 1;
}

/*
 * Every value at the dotted @parts below @node that names @from, made to
 * name @to.
 *
 * Generic over the shape on purpose: a list on the way down is walked
 * element by element with the same remaining path, so `rooms.members`
 * reaches each room's list and `agents.review_by` each agent's value
 * without this knowing which sections are lists.  A list at the end is
 * a list of ids; a scalar at the end is rename_scalar()'s; a mapping at
 * the end is keyed by agent id.
 */
static guint
rename_values_at(YamlNode *node, gchar **parts, const gchar *from,
                 const gchar *to)
{
    YamlNodeType type;
    guint renamed = 0;
    guint i;

    if (node == NULL)
        return 0;

    type = yaml_node_get_node_type(node);

    if (type == YAML_NODE_SEQUENCE) {
        YamlSequence *sequence = yaml_node_get_sequence(node);
        guint length = yaml_sequence_get_length(sequence);

        for (i = 0; i < length; i++) {
            YamlNode *element = yaml_sequence_get_element(sequence, i);

            if (parts[0] != NULL) {
                renamed += rename_values_at(element, parts, from, to);
            } else if (yaml_node_get_node_type(element) ==
                           YAML_NODE_SCALAR &&
                       rename_scalar(element, from, to)) {
                renamed++;
            }
        }

        return renamed;
    }

    if (type == YAML_NODE_MAPPING) {
        if (parts[0] == NULL)
            return rename_member(yaml_node_get_mapping(node), from, to);

        return rename_values_at(
            yaml_mapping_get_member(yaml_node_get_mapping(node), parts[0]),
            parts + 1, from, to);
    }

    if (type == YAML_NODE_SCALAR && parts[0] == NULL &&
        rename_scalar(node, from, to))
        return 1;

    return 0;
}

/*
 * Every condition leaf below @node about @from, made about @to.  The
 * field @member is `agent`, or `team`, whatever the leaf's kind, and no
 * other part of a tree has that name.
 */
static guint
rename_in_condition(YamlNode *node, const gchar *member, const gchar *from,
                    const gchar *to)
{
    guint renamed = 0;
    guint i;

    if (node == NULL)
        return 0;

    if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
        YamlSequence *sequence = yaml_node_get_sequence(node);

        for (i = 0; i < yaml_sequence_get_length(sequence); i++)
            renamed += rename_in_condition(
                yaml_sequence_get_element(sequence, i), member, from, to);
    } else if (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) {
        YamlMapping *mapping = yaml_node_get_mapping(node);

        for (i = 0; i < yaml_mapping_get_size(mapping); i++) {
            const gchar *key = yaml_mapping_get_key(mapping, i);
            YamlNode *value = yaml_mapping_get_value(mapping, i);

            if (value == NULL)
                continue;

            if (yaml_node_get_node_type(value) != YAML_NODE_SCALAR) {
                renamed += rename_in_condition(value, member, from, to);
            } else if (g_strcmp0(key, member) == 0 &&
                       g_strcmp0(yaml_node_get_string(value), from) == 0) {
                yaml_node_set_string(value, to);
                renamed++;
            }
        }
    }

    return renamed;
}

/*
 * The references with a grammar of their own, which the schema's flag
 * cannot describe: a routine's condition tree, and the agent selectors in
 * a federation rule -- where a `!kudu` left behind would stop excluding
 * the agent it was written to keep back.
 */
static guint
rename_in_grammars(YamlNode *root, const gchar *from, const gchar *to)
{
    YamlNode *routines = node_at_path(root, "routines", FALSE);
    YamlNode *rules = node_at_path(root, "federation.rules", FALSE);
    guint renamed = 0;
    guint i;

    if (routines != NULL &&
        yaml_node_get_node_type(routines) == YAML_NODE_SEQUENCE) {
        YamlSequence *sequence = yaml_node_get_sequence(routines);

        for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
            YamlNode *routine = yaml_sequence_get_element(sequence, i);

            if (yaml_node_get_node_type(routine) == YAML_NODE_MAPPING)
                renamed += rename_in_condition(
                    yaml_mapping_get_member(yaml_node_get_mapping(routine),
                                            "when"), "agent", from, to);
        }
    }

    if (rules != NULL &&
        yaml_node_get_node_type(rules) == YAML_NODE_SEQUENCE) {
        YamlSequence *sequence = yaml_node_get_sequence(rules);

        for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
            YamlNode *rule = yaml_sequence_get_element(sequence, i);
            g_autofree gchar *changed = NULL;

            if (yaml_node_get_node_type(rule) != YAML_NODE_SCALAR)
                continue;

            changed = clawt_fed_rule_rename_agent(yaml_node_get_string(rule),
                                                  from, to);
            if (changed != NULL) {
                yaml_node_set_string(rule, changed);
                renamed++;
            }
        }
    }

    return renamed;
}

/*
 * Every value in the config at @root that names the agent @from, made to
 * name @to.  The agent's own `id` is not one of them.
 */
guint
clawt_config_rename_references(YamlNode *root, const gchar *from,
                               const gchar *to)
{
    const ClawtSchemaEntry *schema;
    YamlNode *agents_node = node_at_path(root, "agents", FALSE);
    gsize n_entries = 0;
    guint references = 0;
    guint i;

    /*
     * Every value that names an agent, found by the schema's own flag.
     * A fleet key an agent may also set (CLAWT_SCHEMA_FLAG_PER_AGENT) is
     * looked for inside every agent's block too, under its agent name.
     */
    schema = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        const ClawtSchemaEntry *option = &schema[i];
        g_auto(GStrv) parts = NULL;

        if (!(option->flags & CLAWT_SCHEMA_FLAG_AGENT_REF))
            continue;

        parts = g_strsplit(option->key, ".", -1);
        references += rename_values_at(root, parts, from, to);

        if ((option->flags & CLAWT_SCHEMA_FLAG_PER_AGENT) &&
            !g_str_has_prefix(option->key, "agents.")) {
            const gchar *agent_name = clawt_config_schema_agent_name(option);
            g_auto(GStrv) agent_parts = NULL;

            if (agent_name == NULL || agents_node == NULL)
                continue;

            agent_parts = g_strsplit(agent_name, ".", -1);
            references += rename_values_at(agents_node, agent_parts, from,
                                           to);
        }
    }

    references += rename_in_grammars(root, from, to);

    return references;
}

/* What clawt_config_names() calls what it finds, in a copy nobody keeps. */
#define NOBODY "clawt-nobody"

/* As rename_in_grammars(), of the team @id, and only whether it is named. */
static gboolean
grammars_name_team(YamlNode *root, const gchar *id)
{
    YamlNode *node = node_at_path(root, "routines", FALSE);
    guint i;

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
        YamlSequence *routines = yaml_node_get_sequence(node);

        for (i = 0; i < yaml_sequence_get_length(routines); i++) {
            YamlNode *one = yaml_sequence_get_element(routines, i);

            if (yaml_node_get_node_type(one) == YAML_NODE_MAPPING &&
                rename_in_condition(yaml_mapping_get_member(
                                        yaml_node_get_mapping(one), "when"),
                                    "team", id, NOBODY) > 0)
                return TRUE;
        }
    }

    return FALSE;
}

gboolean
clawt_config_names(ClawtConfig *config, const gchar *id, gboolean team)
{
    const ClawtSchemaEntry *schema;
    g_autoptr(YamlNode) root = NULL;
    g_auto(GStrv) rules = NULL;
    gsize n_entries = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    /* A glob in a rule is for a name nobody has yet, too. */
    rules = clawt_config_get_string_list(config, "federation.rules");
    for (i = 0; rules != NULL && rules[i] != NULL; i++)
        if (clawt_fed_rule_names(rules[i], id, team))
            return TRUE;

    if (config->root == NULL)
        return FALSE;

    /*
     * Asked by renaming in a copy, which knows every place there is: a
     * second walk that only looked would be the one that misses a key.
     */
    root = yaml_node_copy(config->root);
    if (!team)
        return clawt_config_rename_references(root, id, NOBODY) > 0;

    schema = clawt_config_schema_get(&n_entries);
    for (i = 0; i < n_entries; i++) {
        g_auto(GStrv) parts = NULL;

        if (!(schema[i].flags & CLAWT_SCHEMA_FLAG_TEAM_REF))
            continue;
        parts = g_strsplit(schema[i].key, ".", -1);
        if (rename_values_at(root, parts, id, NOBODY) > 0)
            return TRUE;
    }

    return grammars_name_team(root, id);
}

gboolean
clawt_config_rename_agent(ClawtConfig  *self,
                          const gchar  *from,
                          const gchar  *to,
                          guint        *out_references,
                          GError      **error)
{
    YamlNode *agents_node;
    YamlNode *entry = NULL;
    YamlSequence *sequence;
    guint references = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(from != NULL, FALSE);
    g_return_val_if_fail(to != NULL, FALSE);

    if (out_references != NULL)
        *out_references = 0;

    if (g_strcmp0(from, to) == 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' already has that id", from);
        return FALSE;
    }

    /* The rules a new agent's id is held to: it is one. */
    if (!clawt_config_check_new_agent_id(self, to, error))
        return FALSE;

    /* Only an agent written in the file: the others have no entry here. */
    agents_node = node_at_path(self->root, "agents", FALSE);

    if (agents_node != NULL &&
        yaml_node_get_node_type(agents_node) == YAML_NODE_SEQUENCE) {
        sequence = yaml_node_get_sequence(agents_node);

        for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
            YamlNode *element = yaml_sequence_get_element(sequence, i);

            if (yaml_node_get_node_type(element) == YAML_NODE_MAPPING &&
                g_strcmp0(member_string(yaml_node_get_mapping(element), "id"),
                          from) == 0) {
                entry = element;
                break;
            }
        }
    }

    if (entry == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no agent '%s' in the configuration file "
                    "(a scratch, helper or rehearsal agent cannot be "
                    "renamed)", from);
        return FALSE;
    }

    {
        g_autoptr(YamlNode) id_node = yaml_node_new_string(to);

        yaml_mapping_set_member(yaml_node_get_mapping(entry), "id", id_node);
    }

    references = clawt_config_rename_references(self->root, from, to);

    reload_agents(self);

    if (out_references != NULL)
        *out_references = references;

    return TRUE;
}

guint
clawt_config_adopt_libreclaw(ClawtAgentConfig *agent, const gchar *config_path)
{
    static const struct {
        const gchar *from;   /* dotted path in libreclaw's config */
        const gchar *to;     /* the clawtilla agent key */
    } wanted[] = {
        { "ai.provider",      "model.provider" },
        { "ai.model",         "model.model" },
        { "ai.default_effort", "model.effort" },
        { "agent.name",       "name" },
        { NULL, NULL }
    };
    g_autoptr(YamlParser) parser = NULL;
    g_autoptr(GError) error = NULL;
    YamlNode *root;
    guint adopted = 0;
    gsize i;

    g_return_val_if_fail(agent != NULL, 0);

    if (config_path == NULL || !g_file_test(config_path, G_FILE_TEST_EXISTS))
        return 0;

    parser = yaml_parser_new();

    if (!yaml_parser_load_from_file(parser, config_path, &error)) {
        g_info("import: %s could not be read (%s); using the fleet defaults",
               config_path, error->message);
        return 0;
    }

    root = yaml_parser_get_root(parser);

    if (root == NULL)
        return 0;

    for (i = 0; wanted[i].from != NULL; i++) {
        const gchar *value;

        /* Never overrides something the caller has already set. */
        if (clawt_agent_config_has_key(agent, wanted[i].to))
            continue;

        value = lookup_string(root, wanted[i].from);

        if (value == NULL || value[0] == '\0')
            continue;

        if (clawt_agent_config_set_string(agent, wanted[i].to, value))
            adopted++;
    }

    return adopted;
}

/* ── Integration instances ───────────────────────────────────────── */

struct _ClawtIntegrationConfig {
    gint         ref_count;

    ClawtConfig *config;      /* unowned; the config outlives its instances */
    gchar       *name;
    YamlNode    *node;        /* the instance's mapping, unowned */
    gchar       *shadow_reason;

    /*
     * Made by clawtilla rather than read from the file: the broker's
     * per-agent connectors.  Such an instance owns its node, which is in
     * no tree a save would write.
     */
    gboolean     managed;
    YamlNode    *owned_node;
};

static ClawtIntegrationConfig *
clawt_integration_config_new(ClawtConfig *config,
                             const gchar *name,
                             YamlNode    *node)
{
    ClawtIntegrationConfig *self = g_new0(ClawtIntegrationConfig, 1);

    self->ref_count = 1;
    self->config = config;
    self->name = g_strdup(name);
    self->node = node;

    return self;
}

ClawtIntegrationConfig *
clawt_integration_config_ref(ClawtIntegrationConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);

    return self;
}

void
clawt_integration_config_unref(ClawtIntegrationConfig *self)
{
    if (self == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;

    g_free(self->name);
    g_free(self->shadow_reason);
    g_clear_pointer(&self->owned_node, yaml_node_unref);
    g_free(self);
}

G_DEFINE_BOXED_TYPE(ClawtIntegrationConfig, clawt_integration_config,
                    clawt_integration_config_ref,
                    clawt_integration_config_unref)

static void
integration_mark_shadow(ClawtIntegrationConfig *self,
                        const gchar            *format, ...) G_GNUC_PRINTF(2, 3);

static void
integration_mark_shadow(ClawtIntegrationConfig *self, const gchar *format, ...)
{
    va_list args;

    /* The first reason is kept: it is the one that caused the rest. */
    if (self->shadow_reason != NULL)
        return;

    va_start(args, format);
    self->shadow_reason = g_strdup_vprintf(format, args);
    va_end(args);
}

const gchar *
clawt_integration_config_get_name(ClawtIntegrationConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->name;
}

const gchar *
clawt_integration_config_get_type_id(ClawtIntegrationConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return member_string(yaml_node_get_mapping(self->node), "type");
}

gboolean
clawt_integration_config_is_managed(ClawtIntegrationConfig *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return self->managed;
}

gboolean
clawt_integration_config_is_shadow(ClawtIntegrationConfig *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return self->shadow_reason != NULL;
}

const gchar *
clawt_integration_config_get_shadow_reason(ClawtIntegrationConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->shadow_reason;
}

/*
 * A key with nothing after it is not a value.  A form that posted back an
 * empty box had `url: ''` written beside a server's command, and its
 * presence alone made it a remote server at no address.
 */
static gboolean
node_is_blank(YamlNode *node)
{
    const gchar *text;

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
        return FALSE;

    text = yaml_node_get_string(node);

    return text != NULL && *text == '\0';
}

/*
 * Where a key is read from, in order: the agent's own override, then the
 * instance, then nothing.  A blank one is not there, so an override left
 * blank is the instance's value and not the schema's.
 *
 * The schema fallback is applied by the callers rather than here, because
 * only they know what type to turn the default string into.
 */
static YamlNode *
integration_node_for(ClawtIntegrationConfig *self,
                     const gchar            *agent_id,
                     const gchar            *key)
{
    YamlNode *node;

    if (agent_id != NULL) {
        g_autofree gchar *path = g_strdup_printf("per_agent.%s.%s",
                                                 agent_id, key);

        node = node_at_path(self->node, path, FALSE);

        if (node != NULL && !node_is_blank(node))
            return node;
    }

    node = node_at_path(self->node, key, FALSE);

    return node_is_blank(node) ? NULL : node;
}

/*
 * The schema key for one of an instance's own keys.
 *
 * Every key in the list shares the "integrations." prefix whatever the
 * instance's type is, exactly as "rooms.id" does -- the schema describes
 * the shape of an entry, and an entry is one flat mapping.
 */
static gchar *
integration_schema_key(const gchar *key)
{
    return g_strdup_printf("integrations.%s", key);
}

const gchar *
clawt_integration_config_get_string(ClawtIntegrationConfig *self,
                                    const gchar            *agent_id,
                                    const gchar            *key)
{
    YamlNode *node;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    node = integration_node_for(self, agent_id, key);

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR &&
        yaml_node_get_string(node) != NULL)
        return yaml_node_get_string(node);

    {
        g_autofree gchar *schema_key = integration_schema_key(key);

        return schema_default_for(schema_key);
    }
}

gboolean
clawt_integration_config_get_boolean(ClawtIntegrationConfig *self,
                                     const gchar            *agent_id,
                                     const gchar            *key)
{
    YamlNode *node;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    node = integration_node_for(self, agent_id, key);

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
        return node_to_boolean(node);

    schema_key = integration_schema_key(key);

    return string_to_boolean(schema_default_for(schema_key), FALSE);
}

gint64
clawt_integration_config_get_int(ClawtIntegrationConfig *self,
                                 const gchar            *agent_id,
                                 const gchar            *key)
{
    YamlNode *node;
    g_autofree gchar *schema_key = NULL;
    const gchar *fallback;

    g_return_val_if_fail(self != NULL, 0);
    g_return_val_if_fail(key != NULL, 0);

    node = integration_node_for(self, agent_id, key);

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
        return yaml_node_get_int(node);

    schema_key = integration_schema_key(key);
    fallback = schema_default_for(schema_key);

    return fallback != NULL ? g_ascii_strtoll(fallback, NULL, 10) : 0;
}

GStrv
clawt_integration_config_get_string_list(ClawtIntegrationConfig *self,
                                         const gchar            *agent_id,
                                         const gchar            *key)
{
    GStrv value;
    g_autofree gchar *schema_key = NULL;
    const gchar *fallback;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    value = node_to_strv(integration_node_for(self, agent_id, key));

    if (value != NULL)
        return value;

    /* Same schema fallback every other getter here has. */
    schema_key = integration_schema_key(key);
    fallback = schema_default_for(schema_key);

    if (fallback == NULL)
        return g_new0(gchar *, 1);

    return g_strsplit(fallback, ",", -1);
}

GHashTable *
clawt_integration_config_get_mapping(ClawtIntegrationConfig *self,
                                     const gchar            *agent_id,
                                     const gchar            *key)
{
    GHashTable *out;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    out = mapping_to_hash(node_at_path(self->node, key, FALSE));

    /*
     * Merged over the instance's own rather than replacing it.  An agent
     * that had to restate the whole `env` block to change one variable
     * would end up with three copies of it that drift.
     */
    if (agent_id != NULL) {
        g_autofree gchar *path = g_strdup_printf("per_agent.%s.%s",
                                                 agent_id, key);
        g_autoptr(GHashTable) overrides =
            mapping_to_hash(node_at_path(self->node, path, FALSE));
        GHashTableIter iter;
        gpointer k;
        gpointer v;

        g_hash_table_iter_init(&iter, overrides);

        while (g_hash_table_iter_next(&iter, &k, &v))
            g_hash_table_insert(out, g_strdup(k), g_strdup(v));
    }

    return out;
}

ClawtSecretRef *
clawt_integration_config_get_secret(ClawtIntegrationConfig *self,
                                    const gchar            *agent_id,
                                    const gchar            *key)
{
    YamlNode *node;
    ClawtSecretBackend default_backend;
    g_autoptr(GError) error = NULL;
    ClawtSecretRef *ref;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    node = integration_node_for(self, agent_id, key);

    if (node == NULL)
        return NULL;

    default_backend = (ClawtSecretBackend)
        clawt_config_get_enum(self->config, "secrets.default_backend");

    ref = clawt_secret_ref_parse(node, default_backend, &error);

    if (ref == NULL && error != NULL) {
        g_warning("integration %s: %s: %s", self->name, key, error->message);
        return NULL;
    }

    return ref;
}

gboolean
clawt_integration_config_has_key(ClawtIntegrationConfig *self,
                                 const gchar            *agent_id,
                                 const gchar            *key)
{
    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    return integration_node_for(self, agent_id, key) != NULL;
}

gboolean
clawt_integration_config_get_enabled(ClawtIntegrationConfig *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    if (self->shadow_reason != NULL)
        return FALSE;

    return clawt_integration_config_get_boolean(self, NULL, "enabled");
}

ClawtScope
clawt_integration_config_get_scope(ClawtIntegrationConfig *self)
{
    const gchar *nick;
    gint value = 0;

    g_return_val_if_fail(self != NULL, CLAWT_SCOPE_NONE);

    nick = clawt_integration_config_get_string(self, NULL, "scope");

    if (nick == NULL)
        return CLAWT_SCOPE_SELECTED;

    if (!clawt_enum_from_nick(CLAWT_TYPE_SCOPE, nick, &value)) {
        /*
         * An unrecognised scope reaches nobody rather than everybody.  The
         * two failure modes are not symmetric: a typo that hands a
         * credential to the whole fleet is a great deal worse than one
         * that hands it to nothing and says so.
         */
        g_warning("integration %s: '%s' is not a scope; reaching nobody",
                  self->name, nick);
        return CLAWT_SCOPE_NONE;
    }

    return (ClawtScope)value;
}

GStrv
clawt_integration_config_get_agents(ClawtIntegrationConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return node_to_strv(node_at_path(self->node, "agents", FALSE));
}

gboolean
clawt_integration_config_covers_on_team(ClawtIntegrationConfig *self,
                                        const gchar            *agent_id,
                                        const gchar            *team)
{
    g_auto(GStrv) agents = NULL;
    g_auto(GStrv) teams = NULL;

    g_return_val_if_fail(self != NULL, FALSE);

    if (!clawt_integration_config_get_enabled(self))
        return FALSE;

    agents = clawt_integration_config_get_agents(self);
    teams = node_to_strv(node_at_path(self->node, "teams", FALSE));

    /*
     * Through the shared rule rather than a copy of it. This was a copy,
     * and the fleet's shared folders were about to be a second -- two
     * implementations of "who gets this" that would have differed
     * exactly once.
     */
    return clawt_scope_covers(clawt_integration_config_get_scope(self),
                              (const gchar *const *)agents,
                              (const gchar *const *)teams,
                              agent_id, team);
}

gboolean
clawt_integration_config_covers(ClawtIntegrationConfig *self,
                                const gchar            *agent_id)
{
    g_auto(GStrv) teams = NULL;

    g_return_val_if_fail(self != NULL, FALSE);

    /*
     * A `teams:` entry cannot be judged without a team, and answering
     * FALSE for it silently is what made every team-scoped integration
     * reach nobody while reporting itself as configured.  Say so rather
     * than answering confidently about a scope this form cannot see.
     */
    teams = node_to_strv(node_at_path(self->node, "teams", FALSE));

    if (teams != NULL && teams[0] != NULL)
        g_warning("integration '%s' is scoped by team; asking whether it "
                  "covers '%s' without one cannot answer that",
                  clawt_integration_config_get_name(self),
                  agent_id != NULL ? agent_id : "(none)");

    return clawt_integration_config_covers_on_team(self, agent_id, NULL);
}

gboolean
clawt_integration_config_covers_agent(ClawtIntegrationConfig *self,
                                      ClawtAgentConfig       *agent)
{
    g_return_val_if_fail(self != NULL, FALSE);

    if (agent == NULL)
        return FALSE;

    return clawt_integration_config_covers_on_team(
        self, clawt_agent_config_get_id(agent),
        clawt_agent_config_get_string(agent, "team"));
}

/*
 * The mapping a write lands in: the instance itself, or the agent's own
 * block under per_agent, created on demand.
 */
static YamlNode *
integration_write_root(ClawtIntegrationConfig *self, const gchar *agent_id)
{
    g_autofree gchar *path = NULL;

    if (agent_id == NULL)
        return self->node;

    path = g_strdup_printf("per_agent.%s", agent_id);

    return node_at_path(self->node, path, TRUE);
}

/*
 * Removes a key, and then removes the per-agent block if that emptied it.
 *
 * Without the second half, clearing an override leaves `per_agent: {agent:
 * {}}` behind -- which reads, correctly but uselessly, as "this agent has
 * overrides" in every listing that shows them.
 */
static gboolean
integration_unset(ClawtIntegrationConfig *self,
                  const gchar            *agent_id,
                  const gchar            *key)
{
    YamlNode *root = integration_write_root(self, agent_id);
    YamlMapping *mapping;

    if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
        return FALSE;

    mapping = yaml_node_get_mapping(root);

    if (yaml_mapping_get_member(mapping, key) == NULL)
        return FALSE;

    yaml_mapping_remove_member(mapping, key);

    if (agent_id != NULL && yaml_mapping_get_size(mapping) == 0) {
        YamlNode *per_agent = node_at_path(self->node, "per_agent", FALSE);

        if (per_agent != NULL &&
            yaml_node_get_node_type(per_agent) == YAML_NODE_MAPPING) {
            YamlMapping *outer = yaml_node_get_mapping(per_agent);

            yaml_mapping_remove_member(outer, agent_id);

            if (yaml_mapping_get_size(outer) == 0)
                yaml_mapping_remove_member(yaml_node_get_mapping(self->node),
                                           "per_agent");
        }
    }

    return TRUE;
}

gboolean
clawt_integration_config_set_string(ClawtIntegrationConfig *self,
                                    const gchar            *agent_id,
                                    const gchar            *key,
                                    const gchar            *value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    if (value == NULL)
        return integration_unset(self, agent_id, key);

    node = yaml_node_new_string(value);
    schema_key = integration_schema_key(key);

    return set_scalar(integration_write_root(self, agent_id), key,
                      node, agent_id == NULL ? schema_key : NULL);
}

gboolean
clawt_integration_config_set_boolean(ClawtIntegrationConfig *self,
                                     const gchar            *agent_id,
                                     const gchar            *key,
                                     gboolean                value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    node = yaml_node_new_boolean(value);
    schema_key = integration_schema_key(key);

    return set_scalar(integration_write_root(self, agent_id), key,
                      node, agent_id == NULL ? schema_key : NULL);
}

gboolean
clawt_integration_config_set_int(ClawtIntegrationConfig *self,
                                 const gchar            *agent_id,
                                 const gchar            *key,
                                 gint64                  value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    node = yaml_node_new_int(value);
    schema_key = integration_schema_key(key);

    return set_scalar(integration_write_root(self, agent_id), key,
                      node, agent_id == NULL ? schema_key : NULL);
}

gboolean
clawt_integration_config_set_string_list(ClawtIntegrationConfig *self,
                                         const gchar            *agent_id,
                                         const gchar            *key,
                                         const gchar *const     *values)
{
    g_autoptr(YamlNode) node = NULL;
    g_autoptr(YamlSequence) sequence = NULL;
    g_autofree gchar *schema_key = NULL;
    guint i;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    schema_key = integration_schema_key(key);

    /*
     * An empty list is the absence of one, except where the schema has a
     * default: there, no key means the default, so everything switched
     * off is written as the empty list it is.
     */
    if (values == NULL ||
        (values[0] == NULL && schema_default_for(schema_key) == NULL))
        return integration_unset(self, agent_id, key);

    sequence = yaml_sequence_new();

    for (i = 0; values[i] != NULL; i++) {
        g_autoptr(YamlNode) element = yaml_node_new_string(values[i]);

        yaml_sequence_add_element(sequence, element);
    }

    node = yaml_node_new_sequence(sequence);

    return set_scalar(integration_write_root(self, agent_id), key,
                      node, agent_id == NULL ? schema_key : NULL);
}

gboolean
clawt_integration_config_set_secret(ClawtIntegrationConfig *self,
                                    const gchar            *agent_id,
                                    const gchar            *key,
                                    ClawtSecretBackend      backend,
                                    const gchar            *locator)
{
    g_autoptr(YamlNode) node = NULL;
    g_autoptr(YamlMapping) mapping = NULL;
    g_autoptr(YamlNode) value = NULL;
    g_autofree gchar *schema_key = NULL;
    const gchar *backend_key;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    if (locator == NULL)
        return integration_unset(self, agent_id, key);

    switch (backend) {
    case CLAWT_SECRET_BACKEND_ENV:
        backend_key = "env";
        break;
    case CLAWT_SECRET_BACKEND_COMMAND:
        backend_key = "command";
        break;
    case CLAWT_SECRET_BACKEND_FILE:
    default:
        backend_key = "file";
        break;
    }

    mapping = yaml_mapping_new();
    value = yaml_node_new_string(locator);
    yaml_mapping_set_member(mapping, backend_key, value);
    node = yaml_node_new_mapping(mapping);
    schema_key = integration_schema_key(key);

    return set_scalar(integration_write_root(self, agent_id), key,
                      node, agent_id == NULL ? schema_key : NULL);
}

gboolean
clawt_integration_config_set_scope(ClawtIntegrationConfig *self,
                                   ClawtScope   scope,
                                   const gchar *const     *agents)
{
    const gchar *nick;

    g_return_val_if_fail(self != NULL, FALSE);

    nick = clawt_enum_to_nick(CLAWT_TYPE_SCOPE, (gint)scope);

    if (nick == NULL)
        return FALSE;

    if (!clawt_integration_config_set_string(self, NULL, "scope", nick))
        return FALSE;

    /*
     * The agent list is written whenever it is given, whatever the scope.
     * Keeping it under `all` is what lets the UI offer "back to these
     * three" instead of an empty box.
     */
    if (agents != NULL)
        clawt_integration_config_set_string_list(self, NULL, "agents", agents);

    return TRUE;
}

gboolean
clawt_integration_config_set_enabled(ClawtIntegrationConfig *self,
                                     gboolean                enabled)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return clawt_integration_config_set_boolean(self, NULL, "enabled",
                                                enabled);
}

/*
 * Rebuilds the instance list from the YAML tree, exactly as reload_agents()
 * does for agents and for the same reason.
 */
/*
 * The broker's connectors, one per gateway server the fleet names.
 *
 * Made here, where every other instance is, so the daemon's resolver, the
 * relay a CLI starts and the bwrap box all find the same connector by the
 * same name -- one list, not a second path through each of them.  They
 * are kept out of the file: the config says which server an agent uses,
 * and this is derived from it, so writing it back would be a second copy
 * to disagree with the first.  A name somebody already used for their own
 * integration wins, with a warning, because theirs is a decision.
 */
static void
add_broker_connectors(ClawtConfig *self, GHashTable *seen)
{
    g_autoptr(GPtrArray) nodes = NULL;
    guint i;

    nodes = clawt_broker_connector_nodes(self, self->warnings);

    for (i = 0; nodes != NULL && i < nodes->len; i++) {
        YamlNode *node = g_ptr_array_index(nodes, i);
        const gchar *name = member_string(yaml_node_get_mapping(node),
                                          "name");
        ClawtIntegrationConfig *instance;

        if (name == NULL)
            continue;

        if (seen != NULL && g_hash_table_contains(seen, name)) {
            g_ptr_array_add(self->warnings,
                g_strdup_printf("the broker's connector '%s' is not made: "
                                "an integration in the file already has "
                                "that name", name));
            continue;
        }

        instance = clawt_integration_config_new(self, name, node);
        instance->managed = TRUE;
        instance->owned_node = yaml_node_ref(node);
        g_ptr_array_add(self->integrations, instance);
    }
}

void
clawt_config_refresh_broker_connectors(ClawtConfig *self)
{
    g_autoptr(GHashTable) seen = NULL;
    guint i;

    g_return_if_fail(CLAWT_IS_CONFIG(self));

    /*
     * Only the derived ones are replaced: a file instance somebody holds
     * a pointer to stays the same object.
     */
    for (i = self->integrations->len; i > 0; i--) {
        ClawtIntegrationConfig *instance =
            g_ptr_array_index(self->integrations, i - 1);

        if (instance->managed)
            g_ptr_array_remove_index(self->integrations, i - 1);
    }

    seen = g_hash_table_new(g_str_hash, g_str_equal);

    for (i = 0; i < self->integrations->len; i++)
        g_hash_table_add(seen, (gpointer)clawt_integration_config_get_name(
            g_ptr_array_index(self->integrations, i)));

    add_broker_connectors(self, seen);
}

/*
 * Refuse one token path. agent_mark_shadow() keeps the first reason,
 * so a later path on an agent already shadowed is left alone.
 */
static void
shadow_one_exposed_token(ClawtConfig      *self,
                         ClawtAgentConfig *agent,
                         const gchar      *token,
                         const gchar      *key)
{
    g_autoptr(GError) why = NULL;

    if (clawt_agent_config_is_shadow(agent))
        return;

    if (token == NULL || token[0] == '\0')
        return;

    if (!clawt_mount_exposes_sockets(token, self, &why))
        return;

    agent_mark_shadow(agent, "%s: %s", key, why->message);
}

/*
 * A connector token_file is bound read-only into the box of every
 * agent the binding covers. Named here, after the instance list
 * exists, the same way a mount shadows the agent that would receive
 * it (VENTURE #92).
 *
 * One agent: the inline integrations.connector block, and every
 * connector instance that covers it. agent_validate() calls this once
 * the list exists, which is what revalidate() runs. The reload below
 * calls it for the first load, before that flag is set, so the two
 * passes do not each write a reason.
 *
 * Only connector instances are asked whether they cover the agent.
 * clawt_integration_resolve_for_agent() reads every instance's scope,
 * and a misspelt scope warns at that read. That warning belongs to
 * the caller who asked (test-integration.c arms g_test_expect_message
 * after load). Doing it from here fired the warning during
 * clawt_config_load_from_string(), which g_test treats as fatal.
 */
static void
shadow_agent_exposed_connector_tokens(ClawtConfig      *self,
                                      ClawtAgentConfig *agent)
{
    GPtrArray *instances;
    const gchar *agent_id;
    guint j;

    if (clawt_agent_config_is_shadow(agent))
        return;

    agent_id = clawt_agent_config_get_id(agent);
    instances = clawt_config_get_integrations(self);

    /*
     * An inline block is integrations.connector on the agent.
     * connector is not one_per_agent, so a shared instance is
     * checked as well, matching resolve_for_agent().
     */
    if (clawt_integration_is_enabled(agent, "connector")) {
        g_autofree gchar *key = NULL;
        const gchar *token;

        key = g_strdup_printf(
            "agents.%s.integrations.connector.token_file",
            agent_id != NULL ? agent_id : "");
        token = clawt_agent_config_get_string(
            agent, "integrations.connector.token_file");
        shadow_one_exposed_token(self, agent, token, key);
    }

    for (j = 0; instances != NULL && j < instances->len; j++) {
        ClawtIntegrationConfig *instance =
            g_ptr_array_index(instances, j);
        const gchar *type;
        const gchar *token;
        const gchar *base;
        const gchar *name;
        g_autofree gchar *key = NULL;

        if (clawt_agent_config_is_shadow(agent))
            break;

        type = clawt_integration_config_get_type_id(instance);

        if (g_strcmp0(type, "connector") != 0)
            continue;

        if (!clawt_integration_config_covers_agent(instance, agent))
            continue;

        token = clawt_integration_config_get_string(instance, agent_id,
                                                    "token_file");
        name = clawt_integration_config_get_name(instance);
        base = clawt_integration_config_get_string(instance, NULL,
                                                   "token_file");

        if (g_strcmp0(base, token) == 0)
            key = g_strdup_printf("integrations.%s.token_file",
                                  name != NULL ? name : "");
        else
            key = g_strdup_printf(
                "integrations.%s.per_agent.%s.token_file",
                name != NULL ? name : "",
                agent_id != NULL ? agent_id : "");

        shadow_one_exposed_token(self, agent, token, key);
    }
}

static void
shadow_exposed_connector_tokens(ClawtConfig *self)
{
    GPtrArray *agents;
    guint i;

    agents = self->agents;

    for (i = 0; agents != NULL && i < agents->len; i++)
        shadow_agent_exposed_connector_tokens(
            self, g_ptr_array_index(agents, i));
}

static void
reload_integrations(ClawtConfig *self)
{
    YamlNode *node;
    YamlSequence *sequence;
    g_autoptr(GHashTable) seen = NULL;
    guint i;
    guint length;

    g_ptr_array_set_size(self->integrations, 0);

    node = node_at_path(self->root, "integrations", FALSE);
    seen = g_hash_table_new(g_str_hash, g_str_equal);

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE) {
        add_broker_connectors(self, seen);
        shadow_exposed_connector_tokens(self);
        self->integrations_ready = TRUE;
        return;
    }

    sequence = yaml_node_get_sequence(node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        ClawtIntegrationConfig *instance;
        const gchar *name;

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING) {
            g_ptr_array_add(self->warnings,
                g_strdup_printf("integrations[%u] is not a mapping; ignored",
                                i));
            continue;
        }

        name = member_string(yaml_node_get_mapping(element), "name");

        if (name == NULL) {
            g_ptr_array_add(self->warnings,
                g_strdup_printf("integrations[%u] has no name; ignored", i));
            continue;
        }

        instance = clawt_integration_config_new(self, name, element);

        if (g_hash_table_contains(seen, name))
            integration_mark_shadow(instance,
                                    "another integration already uses the "
                                    "name '%s'", name);
        else
            g_hash_table_add(seen, (gpointer)name);

        if (clawt_integration_config_get_type_id(instance) == NULL)
            integration_mark_shadow(instance, "no type is set");

        if (clawt_integration_config_is_shadow(instance))
            g_ptr_array_add(self->warnings,
                g_strdup_printf("integration '%s' disabled: %s", name,
                    clawt_integration_config_get_shadow_reason(instance)));

        g_ptr_array_add(self->integrations, instance);
    }

    add_broker_connectors(self, seen);
    shadow_exposed_connector_tokens(self);
    self->integrations_ready = TRUE;
}

GPtrArray *
clawt_config_get_integrations(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    return self->integrations;
}

ClawtIntegrationConfig *
clawt_config_get_integration(ClawtConfig *self, const gchar *name)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    if (name == NULL)
        return NULL;

    for (i = 0; i < self->integrations->len; i++) {
        ClawtIntegrationConfig *instance =
            g_ptr_array_index(self->integrations, i);

        if (g_strcmp0(clawt_integration_config_get_name(instance), name) == 0)
            return instance;
    }

    return NULL;
}

ClawtIntegrationConfig *
clawt_config_add_integration(ClawtConfig  *self,
                             const gchar  *name,
                             const gchar  *type_id,
                             GError      **error)
{
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(YamlNode) name_node = NULL;
    g_autoptr(YamlNode) type_node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    /*
     * The same id rules as an agent, because the name becomes a key in
     * the agent's .mcp.json and a file name under its credentials
     * directory.  A name with a slash in it would write outside both.
     */
    if (!clawt_is_valid_id(name)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a usable integration name: names may hold "
                    "only lowercase letters, digits, '-' and '_', and must "
                    "not start with punctuation",
                    name != NULL ? name : "");
        return NULL;
    }

    if (type_id == NULL || *type_id == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "an integration needs a type");
        return NULL;
    }

    if (clawt_config_get_integration(self, name) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "an integration called '%s' already exists", name);
        return NULL;
    }

    entry = yaml_node_new_mapping(NULL);
    name_node = yaml_node_new_string(name);
    type_node = yaml_node_new_string(type_id);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), "name", name_node);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), "type", type_node);

    if (!clawt_config_list_add(self->root, "integrations", entry, error))
        return NULL;

    reload_integrations(self);

    return clawt_config_get_integration(self, name);
}

gboolean
clawt_config_remove_integration(ClawtConfig *self, const gchar *name)
{
    YamlNode *list;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(name != NULL, FALSE);

    list = node_at_path(self->root, "integrations", FALSE);

    if (list == NULL || yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
        return FALSE;

    sequence = yaml_node_get_sequence(list);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "name"),
                      name) != 0)
            continue;

        yaml_sequence_remove_element(sequence, i);
        reload_integrations(self);
        return TRUE;
    }

    return FALSE;
}

/*
 * Resolves an `env` mapping, where a value may be a literal or a secret.
 *
 * The two are told apart by node type rather than by a marker, which is
 * how a secret reference is spelled everywhere else in this file: a
 * scalar is the value, a mapping is `{env: NAME}` or `{file: PATH}` and
 * is fetched.  Without this an MCP server needing an API key could only
 * be given one by writing it into clawtilla.yaml, which is the single
 * thing the secret machinery exists to prevent.
 */
GHashTable *
clawt_integration_config_collect_env(ClawtIntegrationConfig  *self,
                                     const gchar             *agent_id,
                                     const gchar             *key,
                                     GHashTable             **refs,
                                     GError                 **error)
{
    g_autoptr(GHashTable) out = NULL;
    g_autoptr(GHashTable) found = NULL;
    ClawtSecretBackend default_backend;
    guint pass;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);
    g_return_val_if_fail(refs != NULL, NULL);

    *refs = NULL;
    out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    found = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                  (GDestroyNotify)clawt_secret_ref_free);
    default_backend = (ClawtSecretBackend)
        clawt_config_get_enum(self->config, "secrets.default_backend");

    /*
     * The instance's own values first, then the agent's, so an override
     * replaces one variable without restating the block -- a literal
     * replacing a reference as well as the other way round.
     */
    for (pass = 0; pass < 2; pass++) {
        YamlNode *node;
        YamlMapping *mapping;
        GList *members;
        GList *l;

        if (pass == 0) {
            node = node_at_path(self->node, key, FALSE);
        } else {
            g_autofree gchar *path = NULL;

            if (agent_id == NULL)
                break;

            path = g_strdup_printf("per_agent.%s.%s", agent_id, key);
            node = node_at_path(self->node, path, FALSE);
        }

        if (node == NULL ||
            yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
            continue;

        mapping = yaml_node_get_mapping(node);
        members = yaml_mapping_get_members(mapping);

        for (l = members; l != NULL; l = l->next) {
            const gchar *name = l->data;
            YamlNode *value = yaml_mapping_get_member(mapping, name);

            if (value == NULL)
                continue;

            if (yaml_node_get_node_type(value) == YAML_NODE_SCALAR) {
                g_hash_table_remove(found, name);
                g_hash_table_insert(out, g_strdup(name),
                                    g_strdup(yaml_node_get_string(value)));
                continue;
            }

            {
                g_autoptr(GError) local = NULL;
                ClawtSecretRef *ref;

                ref = clawt_secret_ref_parse(value, default_backend, &local);

                if (ref == NULL) {
                    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                                "integration '%s': %s.%s is neither a value "
                                "nor a secret reference: %s",
                                self->name, key, name,
                                local != NULL ? local->message
                                              : "unknown reason");
                    g_list_free(members);
                    return NULL;
                }

                g_hash_table_remove(out, name);
                g_hash_table_insert(found, g_strdup(name), ref);
            }
        }

        g_list_free(members);
    }

    *refs = g_steal_pointer(&found);

    return g_steal_pointer(&out);
}

gchar *
clawt_integration_config_describe_env(ClawtIntegrationConfig *self,
                                      const gchar            *key)
{
    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    return g_strdup_printf("integration '%s': %s", self->name, key);
}

guint
clawt_integration_config_secret_timeout(ClawtIntegrationConfig *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return (guint)clawt_config_get_int(self->config,
                                       "secrets.command_timeout_seconds");
}

GHashTable *
clawt_integration_config_resolve_env(ClawtIntegrationConfig  *self,
                                     const gchar             *agent_id,
                                     const gchar             *key,
                                     const gchar             *secrets_dir,
                                     GError                 **error)
{
    g_autoptr(GHashTable) out = NULL;
    g_autoptr(GHashTable) refs = NULL;
    GHashTableIter iter;
    gpointer name;
    gpointer ref;
    guint timeout;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    out = clawt_integration_config_collect_env(self, agent_id, key, &refs,
                                               error);
    if (out == NULL)
        return NULL;

    timeout = clawt_integration_config_secret_timeout(self);

    g_hash_table_iter_init(&iter, refs);

    while (g_hash_table_iter_next(&iter, &name, &ref)) {
        g_autoptr(GError) local = NULL;
        gchar *resolved = clawt_secret_ref_resolve(ref, secrets_dir, timeout,
                                                   &local);

        if (resolved == NULL) {
            g_autofree gchar *described = clawt_secret_ref_describe(ref);

            /*
             * Named by reference, never by value.  A failure here is one
             * variable's worth of trouble and the message has to be
             * enough to fix it without being enough to leak it.
             */
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                        "integration '%s': %s.%s: could not resolve %s: %s",
                        self->name, key, (const gchar *)name, described,
                        local != NULL ? local->message : "unknown reason");
            return NULL;
        }

        g_hash_table_insert(out, g_strdup(name), resolved);
    }

    return g_steal_pointer(&out);
}

/* ── Routines ────────────────────────────────────────────────────── */

struct _ClawtRoutine {
    gint         ref_count;

    ClawtConfig *config;      /* unowned; the config outlives its routines */
    gchar       *id;
    YamlNode    *node;        /* the routine's mapping, unowned */
    YamlNode    *own_node;    /* the same one, when this is a draft */
};

static ClawtRoutine *
clawt_routine_new(ClawtConfig *config, const gchar *id, YamlNode *node)
{
    ClawtRoutine *self = g_new0(ClawtRoutine, 1);

    self->ref_count = 1;
    self->config = config;
    self->id = g_strdup(id);
    self->node = node;

    return self;
}

ClawtRoutine *
clawt_routine_ref(ClawtRoutine *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);

    return self;
}

void
clawt_routine_unref(ClawtRoutine *self)
{
    if (self == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;

    g_clear_pointer(&self->own_node, yaml_node_unref);
    g_free(self->id);
    g_free(self);
}

/*
 * A copy that is in no config: what an edit would make of the routine,
 * to be judged before the edit is made.
 */
ClawtRoutine *
clawt_routine_draft(ClawtRoutine *self)
{
    g_autoptr(JsonNode) fields = NULL;
    ClawtRoutine *draft;

    g_return_val_if_fail(self != NULL, NULL);

    fields = clawt_config_json_from_yaml(self->node);
    draft = clawt_routine_new(self->config, self->id, NULL);
    draft->own_node = clawt_config_yaml_from_json(fields);
    draft->node = draft->own_node;

    return draft;
}

G_DEFINE_BOXED_TYPE(ClawtRoutine, clawt_routine,
                    clawt_routine_ref, clawt_routine_unref)

const gchar *
clawt_routine_get_id(ClawtRoutine *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->id;
}

static gchar *
routine_schema_key(const gchar *key)
{
    return g_strdup_printf("routines.%s", key);
}

const gchar *
clawt_routine_get_string(ClawtRoutine *self, const gchar *key)
{
    YamlNode *node;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    node = node_at_path(self->node, key, FALSE);

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
        return yaml_node_get_string(node);

    schema_key = routine_schema_key(key);

    return schema_default_for(schema_key);
}

gboolean
clawt_routine_get_boolean(ClawtRoutine *self, const gchar *key)
{
    YamlNode *node;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    node = node_at_path(self->node, key, FALSE);

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
        return node_to_boolean(node);

    schema_key = routine_schema_key(key);

    return string_to_boolean(schema_default_for(schema_key), FALSE);
}

gint64
clawt_routine_get_int(ClawtRoutine *self, const gchar *key)
{
    YamlNode *node;
    g_autofree gchar *schema_key = NULL;
    const gchar *fallback;

    g_return_val_if_fail(self != NULL, 0);
    g_return_val_if_fail(key != NULL, 0);

    node = node_at_path(self->node, key, FALSE);

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
        return yaml_node_get_int(node);

    schema_key = routine_schema_key(key);
    fallback = schema_default_for(schema_key);

    return fallback != NULL ? g_ascii_strtoll(fallback, NULL, 10) : 0;
}

gboolean
clawt_routine_has_key(ClawtRoutine *self, const gchar *key)
{
    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    return node_at_path(self->node, key, FALSE) != NULL;
}

gboolean
clawt_routine_set_string(ClawtRoutine *self, const gchar *key,
                         const gchar *value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    if (value == NULL) {
        YamlMapping *mapping = yaml_node_get_mapping(self->node);

        if (yaml_mapping_get_member(mapping, key) == NULL)
            return FALSE;

        yaml_mapping_remove_member(mapping, key);
        return TRUE;
    }

    node = yaml_node_new_string(value);
    schema_key = routine_schema_key(key);

    return set_scalar(self->node, key, node, schema_key);
}

gboolean
clawt_routine_set_boolean(ClawtRoutine *self, const gchar *key,
                          gboolean value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    node = yaml_node_new_boolean(value);
    schema_key = routine_schema_key(key);

    return set_scalar(self->node, key, node, schema_key);
}

gboolean
clawt_routine_set_int(ClawtRoutine *self, const gchar *key, gint64 value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    node = yaml_node_new_int(value);
    schema_key = routine_schema_key(key);

    return set_scalar(self->node, key, node, schema_key);
}

/* ── JSON and YAML, keeping text as text ─────────────────────────── */

/*
 * yaml-glib keeps a scalar as its text plus a type it guessed from that
 * text, and yaml_node_to_json_node() reports the guess.  The guess does
 * not look at how the scalar was written, so `command: 'true'` -- which
 * YAML itself says is a string -- came back as the boolean true, and a
 * command leaf whose command was `true` handed NULL to
 * g_shell_parse_argv() after a reload (VENTURE #46).  The style is kept
 * by the parser, so the two functions below read it.
 */

/* Whether yaml-glib would read @text back as something other than text. */
static gboolean
yaml_text_is_ambiguous(const gchar *text)
{
    g_autoptr(YamlNode) probe = NULL;
    g_autoptr(JsonNode) read = NULL;

    if (text == NULL)
        return FALSE;

    probe = yaml_node_new_string(text);
    read = yaml_node_to_json_node(probe);

    return read == NULL || !JSON_NODE_HOLDS_VALUE(read) ||
           json_node_get_value_type(read) != G_TYPE_STRING;
}

YamlNode *
clawt_config_yaml_from_json(JsonNode *node)
{
    g_return_val_if_fail(node != NULL, NULL);

    if (JSON_NODE_HOLDS_OBJECT(node)) {
        JsonObject *object = json_node_get_object(node);
        g_autoptr(YamlMapping) mapping = yaml_mapping_new();
        g_autoptr(GList) members = json_object_get_members(object);
        GList *link;

        for (link = members; link != NULL; link = link->next) {
            const gchar *name = link->data;
            g_autoptr(YamlNode) child = clawt_config_yaml_from_json(
                json_object_get_member(object, name));

            yaml_mapping_set_member(mapping, name, child);
        }

        return yaml_node_new_mapping(mapping);
    }

    if (JSON_NODE_HOLDS_ARRAY(node)) {
        JsonArray *array = json_node_get_array(node);
        g_autoptr(YamlSequence) sequence = yaml_sequence_new();
        guint i;

        for (i = 0; i < json_array_get_length(array); i++) {
            g_autoptr(YamlNode) child = clawt_config_yaml_from_json(
                json_array_get_element(array, i));

            yaml_sequence_add_element(sequence, child);
        }

        return yaml_node_new_sequence(sequence);
    }

    if (JSON_NODE_HOLDS_VALUE(node) &&
        json_node_get_value_type(node) == G_TYPE_STRING) {
        const gchar *text = json_node_get_string(node);
        YamlNode *scalar = yaml_node_new_string(text);

        /*
         * Quoted only when it has to be, so the rest of the file keeps
         * the plain style a person wrote it in.  The generator would
         * quote this text on its own; marking the node is what makes
         * the copy in memory read back as text before any save.
         */
        if (yaml_text_is_ambiguous(text))
            yaml_node_set_scalar_style(scalar, YAML_SCALAR_STYLE_SINGLE_QUOTED);

        return scalar;
    }

    /* Numbers, booleans and null mean what they say in both. */
    return yaml_node_from_json_node(node);
}

JsonNode *
clawt_config_json_from_yaml(YamlNode *node)
{
    g_return_val_if_fail(node != NULL, NULL);

    switch (yaml_node_get_node_type(node)) {
    case YAML_NODE_MAPPING: {
        YamlMapping *mapping = yaml_node_get_mapping(node);
        g_autoptr(GList) members = yaml_mapping_get_members(mapping);
        JsonObject *object = json_object_new();
        JsonNode *json = json_node_new(JSON_NODE_OBJECT);
        GList *link;

        for (link = members; link != NULL; link = link->next) {
            const gchar *name = link->data;

            json_object_set_member(object, name,
                                   clawt_config_json_from_yaml(
                                       yaml_mapping_get_member(mapping,
                                                               name)));
        }

        json_node_take_object(json, object);
        return json;
    }

    case YAML_NODE_SEQUENCE: {
        YamlSequence *sequence = yaml_node_get_sequence(node);
        JsonArray *array = json_array_new();
        JsonNode *json = json_node_new(JSON_NODE_ARRAY);
        guint i;

        for (i = 0; i < yaml_sequence_get_length(sequence); i++)
            json_array_add_element(array,
                                   clawt_config_json_from_yaml(
                                       yaml_sequence_get_element(sequence,
                                                                 i)));

        json_node_take_array(json, array);
        return json;
    }

    case YAML_NODE_SCALAR:
        switch (yaml_node_get_scalar_style(node)) {
        case YAML_SCALAR_STYLE_SINGLE_QUOTED:
        case YAML_SCALAR_STYLE_DOUBLE_QUOTED:
        case YAML_SCALAR_STYLE_LITERAL:
        case YAML_SCALAR_STYLE_FOLDED: {
            /* Written as text: never resolved to a number or a boolean. */
            JsonNode *json = json_node_new(JSON_NODE_VALUE);
            const gchar *text = yaml_node_get_scalar(node);

            json_node_set_string(json, text != NULL ? text : "");
            return json;
        }

        case YAML_SCALAR_STYLE_ANY:
        case YAML_SCALAR_STYLE_PLAIN:
        default:
            return yaml_node_to_json_node(node);
        }

    case YAML_NODE_NULL:
    default:
        return yaml_node_to_json_node(node);
    }
}

JsonNode *
clawt_routine_get_json(ClawtRoutine *self, const gchar *key)
{
    YamlNode *node;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    node = node_at_path(self->node, key, FALSE);

    if (node == NULL)
        return NULL;

    return clawt_config_json_from_yaml(node);
}

gboolean
clawt_routine_set_json(ClawtRoutine *self, const gchar *key, JsonNode *value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;
    YamlMapping *mapping;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    if (value == NULL) {
        mapping = yaml_node_get_mapping(self->node);

        if (yaml_mapping_get_member(mapping, key) == NULL)
            return FALSE;

        yaml_mapping_remove_member(mapping, key);

        return TRUE;
    }

    node = clawt_config_yaml_from_json(value);
    schema_key = routine_schema_key(key);

    return set_scalar(self->node, key, node, schema_key);
}

gint64
clawt_routine_get_interval(ClawtRoutine *self)
{
    const gchar *every;
    gint64 seconds = 0;

    g_return_val_if_fail(self != NULL, 0);

    /* A simple routine is woken by its schedule, whatever `every` says. */
    if (g_strcmp0(clawt_routine_get_string(self, "kind"), "conditional") != 0)
        return 0;

    every = clawt_routine_get_string(self, "every");

    if (every == NULL || *every == '\0' ||
        !clawt_condition_parse_duration(every, &seconds, NULL))
        return 0;

    /* `every: 0` is every tick, which is an interval and not none. */
    return MAX(seconds, 1);
}

gchar *
clawt_routine_get_cron(ClawtRoutine *self, GError **error)
{
    const gchar *schedule;
    const gchar *at;
    g_autoptr(GError) local = NULL;
    gchar *expression;

    g_return_val_if_fail(self != NULL, NULL);

    schedule = clawt_routine_get_string(self, "schedule");
    at = clawt_routine_get_string(self, "at");
    expression = clawt_cron_from_preset(
        schedule, at, clawt_routine_get_string(self, "weekday"),
        clawt_routine_get_string(self, "cron"), &local);

    /*
     * `at: 9:30pm` was saved while only its beginning was read, and has
     * been running at 09:30.  It keeps doing that, with a warning at load,
     * rather than stopping for good on an upgrade.
     */
    if (local != NULL) {
        g_autofree gchar *leading = clawt_cron_leading_time(at);

        if (leading != NULL && g_strcmp0(leading, at) != 0)
            expression = clawt_cron_from_preset(
                schedule, leading, clawt_routine_get_string(self, "weekday"),
                clawt_routine_get_string(self, "cron"), NULL);

        if (expression == NULL)
            g_propagate_error(error, g_steal_pointer(&local));
    }

    return expression;
}

static void
reload_routines(ClawtConfig *self)
{
    YamlNode *node;
    YamlSequence *sequence;
    g_autoptr(GHashTable) seen = NULL;
    guint i;
    guint length;

    g_ptr_array_set_size(self->routines, 0);

    node = node_at_path(self->root, "routines", FALSE);

    if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
        return;

    seen = g_hash_table_new(g_str_hash, g_str_equal);
    sequence = yaml_node_get_sequence(node);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        const gchar *id;

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING) {
            g_ptr_array_add(self->warnings,
                g_strdup_printf("routines[%u] is not a mapping; ignored", i));
            continue;
        }

        id = member_string(yaml_node_get_mapping(element), "id");

        if (id == NULL) {
            g_ptr_array_add(self->warnings,
                g_strdup_printf("routines[%u] has no id; ignored", i));
            continue;
        }

        if (g_hash_table_contains(seen, id)) {
            g_ptr_array_add(self->warnings,
                g_strdup_printf("two routines are called '%s'; the second "
                                "is ignored", id));
            continue;
        }

        g_hash_table_add(seen, (gpointer)id);
        g_ptr_array_add(self->routines,
                        clawt_routine_new(self, id, element));

        /*
         * Said at load, as well as refused at run time: a read-only
         * routine on a CLI whose own tools cannot be refused would run
         * them unchecked, so it never runs -- and a silent never is the
         * failure the fleet rule about selectors exists for.
         */
        {
            ClawtRoutine *added = g_ptr_array_index(self->routines, self->routines->len - 1);
            const gchar *agent_id = clawt_routine_get_string(added, "agent");
            ClawtAgentConfig *agent = agent_id != NULL
                ? clawt_config_get_agent(self, agent_id) : NULL;

            if (clawt_policy_routine_is_read_only(added) && agent != NULL &&
                !clawt_policy_provider_gates_native_tools(
                    clawt_agent_config_get_string(agent, "model.provider")))
                g_ptr_array_add(self->warnings, g_strdup_printf(
                    "routine '%s' is read-only, and '%s' runs a CLI whose own tools "
                    "clawtilla cannot refuse; it will not run until it is on "
                    "claude-code or claude-tmux", id, agent_id));
        }

        /*
         * And whether the schedule it names can be turned into one.
         *
         * Checked here because a value that cannot be parsed is a
         * load-time fact.  It used to be discovered at every tick
         * instead: clawt_routine_runner's cron_for() warned each time it
         * failed, so one routine whose `at:` could not be read logged
         * roughly once a minute for as long as the daemon was up --
         * 1,368 lines a day from a single config value, on a daemon
         * nobody restarts, burying everything else in the unit's log.
         *
         * A warning rather than a refusal, like every other fleet-level
         * mistake here: a config is edited by hand and half-built states
         * are ordinary.  What is *not* acceptable is the routine then
         * reading as healthy, which is why `routine.list` reports the
         * same failure as `problem` and all three clients now draw it.
         */
        {
            ClawtRoutine *added = g_ptr_array_index(
                self->routines, self->routines->len - 1);
            g_autofree gchar *expression = NULL;
            g_autoptr(GError) schedule_error = NULL;

            /* not of one `every` checks: its schedule decides nothing */
            if (clawt_routine_get_interval(added) == 0)
                expression = clawt_routine_get_cron(added, &schedule_error);

            if (expression == NULL && schedule_error != NULL)
                g_ptr_array_add(
                    self->warnings,
                    g_strdup_printf("routine '%s' will never run: %s", id,
                                    schedule_error->message));
        }
    }
}

GPtrArray *
clawt_config_get_routines(ClawtConfig *self)
{
    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    return self->routines;
}

ClawtRoutine *
clawt_config_get_routine(ClawtConfig *self, const gchar *id)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    if (id == NULL)
        return NULL;

    for (i = 0; i < self->routines->len; i++) {
        ClawtRoutine *routine = g_ptr_array_index(self->routines, i);

        if (g_strcmp0(clawt_routine_get_id(routine), id) == 0)
            return routine;
    }

    return NULL;
}

ClawtRoutine *
clawt_config_add_routine(ClawtConfig *self, const gchar *id, GError **error)
{
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(YamlNode) id_node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    if (!clawt_is_valid_id(id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a usable routine id: ids may hold only "
                    "lowercase letters, digits, '-' and '_', and must not "
                    "start with punctuation", id != NULL ? id : "");
        return NULL;
    }

    if (clawt_config_get_routine(self, id) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "a routine called '%s' already exists", id);
        return NULL;
    }

    entry = yaml_node_new_mapping(NULL);
    id_node = yaml_node_new_string(id);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), "id", id_node);
    if (!clawt_config_list_add(self->root, "routines", entry, error))
        return NULL;

    reload_routines(self);

    return clawt_config_get_routine(self, id);
}

gboolean
clawt_config_remove_routine(ClawtConfig *self, const gchar *id)
{
    YamlNode *list;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    list = node_at_path(self->root, "routines", FALSE);

    if (list == NULL || yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
        return FALSE;

    sequence = yaml_node_get_sequence(list);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        if (g_strcmp0(member_string(yaml_node_get_mapping(element), "id"),
                      id) != 0)
            continue;

        yaml_sequence_remove_element(sequence, i);
        reload_routines(self);
        return TRUE;
    }

    return FALSE;
}

/* ── Triggers ────────────────────────────────────────────────────── */

/*
 * The same handle shape as #ClawtRoutine, with two getters it does not
 * need: a trigger's `events` is a list and its `secret` is a reference.
 *
 * Both are here rather than folded into the string getter because a
 * setter that does not dispatch on what the schema says a key is has
 * already cost this codebase a working option -- `deny_paths` was
 * written as a scalar, accepted, saved, and read back as the default,
 * so it denied nothing.
 */
struct _ClawtTrigger {
    gint         ref_count;

    ClawtConfig *config;      /* unowned; the config outlives its triggers */
    gchar       *id;
    YamlNode    *node;        /* the trigger's mapping, unowned */
};

static ClawtTrigger *
clawt_trigger_new(ClawtConfig *config, const gchar *id, YamlNode *node)
{
    ClawtTrigger *self = g_new0(ClawtTrigger, 1);

    self->ref_count = 1;
    self->config = config;
    self->id = g_strdup(id);
    self->node = node;

    return self;
}

ClawtTrigger *
clawt_trigger_ref(ClawtTrigger *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);

    return self;
}

void
clawt_trigger_unref(ClawtTrigger *self)
{
    if (self == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;

    g_free(self->id);
    g_free(self);
}

G_DEFINE_BOXED_TYPE(ClawtTrigger, clawt_trigger,
                    clawt_trigger_ref, clawt_trigger_unref)

const gchar *
clawt_trigger_get_id(ClawtTrigger *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->id;
}

static gchar *
trigger_schema_key(const gchar *key)
{
    return g_strdup_printf("triggers.%s", key);
}

const gchar *
clawt_trigger_get_string(ClawtTrigger *self, const gchar *key)
{
    YamlNode *node;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    node = node_at_path(self->node, key, FALSE);

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
        return yaml_node_get_string(node);

    schema_key = trigger_schema_key(key);

    return schema_default_for(schema_key);
}

gboolean
clawt_trigger_get_boolean(ClawtTrigger *self, const gchar *key)
{
    YamlNode *node;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    node = node_at_path(self->node, key, FALSE);

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
        return node_to_boolean(node);

    schema_key = trigger_schema_key(key);

    return string_to_boolean(schema_default_for(schema_key), FALSE);
}

gint64
clawt_trigger_get_int(ClawtTrigger *self, const gchar *key)
{
    YamlNode *node;
    g_autofree gchar *schema_key = NULL;
    const gchar *fallback;

    g_return_val_if_fail(self != NULL, 0);
    g_return_val_if_fail(key != NULL, 0);

    node = node_at_path(self->node, key, FALSE);

    if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SCALAR)
        return yaml_node_get_int(node);

    schema_key = trigger_schema_key(key);
    fallback = schema_default_for(schema_key);

    return fallback != NULL ? g_ascii_strtoll(fallback, NULL, 10) : 0;
}

GStrv
clawt_trigger_get_string_list(ClawtTrigger *self, const gchar *key)
{
    GStrv value;
    g_autofree gchar *schema_key = NULL;
    const gchar *fallback;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    value = node_to_strv(node_at_path(self->node, key, FALSE));

    if (value != NULL)
        return value;

    schema_key = trigger_schema_key(key);
    fallback = schema_default_for(schema_key);

    if (fallback == NULL)
        return g_new0(gchar *, 1);

    return g_strsplit(fallback, ",", -1);
}

ClawtSecretRef *
clawt_trigger_get_secret(ClawtTrigger *self, const gchar *key)
{
    YamlNode *node;
    ClawtSecretBackend default_backend;
    g_autoptr(GError) error = NULL;
    ClawtSecretRef *ref;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    node = node_at_path(self->node, key, FALSE);

    if (node == NULL)
        return NULL;

    default_backend = (ClawtSecretBackend)
        clawt_config_get_enum(self->config, "secrets.default_backend");

    ref = clawt_secret_ref_parse(node, default_backend, &error);

    /*
     * A reference that cannot be parsed is a warning and no secret, so
     * the trigger authenticates nothing.  Falling back to "no secret
     * required" would turn a typo into a public endpoint.
     */
    if (ref == NULL && error != NULL) {
        g_warning("trigger %s: %s: %s", self->id, key, error->message);
        return NULL;
    }

    return ref;
}

ClawtTriggerProvider
clawt_trigger_get_provider(ClawtTrigger *self)
{
    const gchar *nick;
    gint value;

    g_return_val_if_fail(self != NULL, CLAWT_TRIGGER_PROVIDER_GENERIC);

    nick = clawt_trigger_get_string(self, "provider");

    if (nick == NULL ||
        !clawt_enum_from_nick(CLAWT_TYPE_TRIGGER_PROVIDER, nick, &value))
        return CLAWT_TRIGGER_PROVIDER_GENERIC;

    return (ClawtTriggerProvider)value;
}

ClawtTriggerMode
clawt_trigger_get_mode(ClawtTrigger *self)
{
	const gchar *nick;
	const ClawtSchemaEntry *entry;
	gint value;

	g_return_val_if_fail(self != NULL, CLAWT_TRIGGER_MODE_RUN);

	nick = clawt_trigger_get_string(self, "mode");

	if (nick != NULL &&
	    clawt_enum_from_nick(CLAWT_TYPE_TRIGGER_MODE, nick, &value))
		return (ClawtTriggerMode)value;

	/*
	 * The schema's default rather than a literal here, so the getter and
	 * the documentation cannot come to disagree about what an unreadable
	 * mode means.
	 */
	entry = clawt_config_schema_lookup("triggers.mode");

	if (entry != NULL && entry->default_value != NULL &&
	    clawt_enum_from_nick(CLAWT_TYPE_TRIGGER_MODE, entry->default_value,
	                         &value))
		return (ClawtTriggerMode)value;

	return CLAWT_TRIGGER_MODE_RUN;
}

GPtrArray *
clawt_trigger_get_match(ClawtTrigger *self, GError **error)
{
	g_autoptr(GPtrArray) out = NULL;
	YamlNode *node;
	YamlSequence *sequence;
	guint length;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);

	out = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_trigger_match_free);
	node = node_at_path(self->node, "match", FALSE);

	/*
	 * Absent, `match: null` and `match: ""` are all "no filter".  The
	 * explicit null is how a hand edit clears one, and it has to read as
	 * cleared rather than as a scalar where a list belonged.
	 */
	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return (GPtrArray *)g_steal_pointer(&out);

	if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
		const gchar *text = yaml_node_get_string(node);

		if (text == NULL || *text == '\0' || g_strcmp0(text, "~") == 0 ||
		    g_ascii_strcasecmp(text, "null") == 0)
			return (GPtrArray *)g_steal_pointer(&out);
	}

	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "match must be a list of path/value pairs, such "
		                    "as [{path: action, value: opened}]");
		return NULL;
	}

	sequence = yaml_node_get_sequence(node);
	length = yaml_sequence_get_length(sequence);

	if (length > CLAWT_TRIGGER_MATCH_MAX) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "match has %u pairs, and at most %u are allowed",
		            length, (guint)CLAWT_TRIGGER_MATCH_MAX);
		return NULL;
	}

	for (i = 0; i < length; i++) {
		YamlNode *element = yaml_sequence_get_element(sequence, i);
		YamlMapping *mapping;
		const gchar *path;
		const gchar *value;
		g_autoptr(GError) local = NULL;

		if (element == NULL ||
		    yaml_node_get_node_type(element) != YAML_NODE_MAPPING) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "match pair %u is not a mapping with a path and "
			            "a value", i + 1);
			return NULL;
		}

		mapping = yaml_node_get_mapping(element);
		path = member_string(mapping, "path");
		value = member_string(mapping, "value");

		if (!clawt_trigger_match_check(path, value, &local)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "match pair %u: %s", i + 1, local->message);
			return NULL;
		}

		g_ptr_array_add(out, clawt_trigger_match_new(path, value));
	}

	return (GPtrArray *)g_steal_pointer(&out);
}

gboolean
clawt_trigger_set_match(ClawtTrigger *self, GPtrArray *matches)
{
	g_autoptr(YamlNode) node = NULL;
	g_autoptr(YamlSequence) sequence = NULL;
	guint i;

	g_return_val_if_fail(self != NULL, FALSE);

	if (matches == NULL || matches->len == 0)
		return clawt_trigger_set_string(self, "match", NULL);

	sequence = yaml_sequence_new();

	for (i = 0; i < matches->len; i++) {
		ClawtTriggerMatch *match = g_ptr_array_index(matches, i);
		g_autoptr(YamlNode) element = yaml_node_new_mapping(NULL);
		g_autoptr(YamlNode) path = yaml_node_new_string(match->path);
		g_autoptr(YamlNode) value = yaml_node_new_string(match->value);
		YamlMapping *mapping = yaml_node_get_mapping(element);

		yaml_mapping_set_member(mapping, "path", path);
		yaml_mapping_set_member(mapping, "value", value);
		yaml_sequence_add_element(sequence, element);
	}

	node = yaml_node_new_sequence(sequence);

	return set_scalar(self->node, "match", node, "triggers.match");
}

gboolean
clawt_trigger_has_key(ClawtTrigger *self, const gchar *key)
{
    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    return node_at_path(self->node, key, FALSE) != NULL;
}

gboolean
clawt_trigger_set_string(ClawtTrigger *self, const gchar *key,
                         const gchar *value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    if (value == NULL) {
        YamlMapping *mapping = yaml_node_get_mapping(self->node);

        if (mapping != NULL)
            yaml_mapping_remove_member(mapping, key);

        return TRUE;
    }

    node = yaml_node_new_string(value);
    schema_key = trigger_schema_key(key);

    return set_scalar(self->node, key, node, schema_key);
}

gboolean
clawt_trigger_set_boolean(ClawtTrigger *self, const gchar *key,
                          gboolean value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    node = yaml_node_new_boolean(value);
    schema_key = trigger_schema_key(key);

    return set_scalar(self->node, key, node, schema_key);
}

gboolean
clawt_trigger_set_int(ClawtTrigger *self, const gchar *key, gint64 value)
{
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    node = yaml_node_new_int(value);
    schema_key = trigger_schema_key(key);

    return set_scalar(self->node, key, node, schema_key);
}

gboolean
clawt_trigger_set_string_list(ClawtTrigger       *self,
                              const gchar        *key,
                              const gchar *const *values)
{
    g_autoptr(YamlNode) node = NULL;
    g_autoptr(YamlSequence) sequence = NULL;
    g_autofree gchar *schema_key = NULL;
    guint i;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    if (values == NULL || values[0] == NULL)
        return clawt_trigger_set_string(self, key, NULL);

    sequence = yaml_sequence_new();

    for (i = 0; values[i] != NULL; i++) {
        g_autoptr(YamlNode) element = yaml_node_new_string(values[i]);

        yaml_sequence_add_element(sequence, element);
    }

    node = yaml_node_new_sequence(sequence);
    schema_key = trigger_schema_key(key);

    return set_scalar(self->node, key, node, schema_key);
}

gboolean
clawt_trigger_set_secret(ClawtTrigger       *self,
                         const gchar        *key,
                         ClawtSecretBackend  backend,
                         const gchar        *locator)
{
    g_autoptr(YamlNode) node = NULL;
    g_autoptr(YamlMapping) mapping = NULL;
    g_autoptr(YamlNode) value = NULL;
    g_autofree gchar *schema_key = NULL;
    const gchar *backend_key;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    if (locator == NULL)
        return clawt_trigger_set_string(self, key, NULL);

    switch (backend) {
    case CLAWT_SECRET_BACKEND_ENV:
        backend_key = "env";
        break;
    case CLAWT_SECRET_BACKEND_COMMAND:
        backend_key = "command";
        break;
    case CLAWT_SECRET_BACKEND_FILE:
    default:
        backend_key = "file";
        break;
    }

    mapping = yaml_mapping_new();
    value = yaml_node_new_string(locator);
    yaml_mapping_set_member(mapping, backend_key, value);
    node = yaml_node_new_mapping(mapping);
    schema_key = trigger_schema_key(key);

    return set_scalar(self->node, key, node, schema_key);
}

/*
 * Rebuilt from the file, with the same three refusals a routine gets.
 *
 * A trigger with no id is worse than a routine with none: an endpoint is
 * derived from it, so an entry nobody can name is an entry nobody can
 * rotate or remove.
 */
static void
reload_triggers(ClawtConfig *self)
{
    YamlNode *list;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_ptr_array_set_size(self->triggers, 0);

    list = node_at_path(self->root, "triggers", FALSE);

    if (list == NULL || yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
        return;

    sequence = yaml_node_get_sequence(list);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        YamlMapping *mapping;
        const gchar *id;

        if (element == NULL ||
            yaml_node_get_node_type(element) != YAML_NODE_MAPPING) {
            g_ptr_array_add(self->warnings,
                            g_strdup_printf("triggers[%u] is not a mapping; "
                                            "ignored", i));
            continue;
        }

        mapping = yaml_node_get_mapping(element);
        id = member_string(mapping, "id");

        if (id == NULL || *id == '\0') {
            g_ptr_array_add(self->warnings,
                            g_strdup_printf("triggers[%u] has no id; "
                                            "ignored", i));
            continue;
        }

        if (clawt_config_get_trigger(self, id) != NULL) {
            g_ptr_array_add(self->warnings,
                            g_strdup_printf("two triggers are called '%s'; "
                                            "the second is ignored", id));
            continue;
        }

        g_ptr_array_add(self->triggers,
                        clawt_trigger_new(self, id, element));
    }
}

GPtrArray *
clawt_config_get_triggers(ClawtConfig *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->triggers;
}

ClawtTrigger *
clawt_config_get_trigger(ClawtConfig *self, const gchar *id)
{
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    if (id == NULL)
        return NULL;

    for (i = 0; i < self->triggers->len; i++) {
        ClawtTrigger *trigger = g_ptr_array_index(self->triggers, i);

        if (g_strcmp0(trigger->id, id) == 0)
            return trigger;
    }

    return NULL;
}

ClawtTrigger *
clawt_config_add_trigger(ClawtConfig  *self,
                         const gchar  *id,
                         GError      **error)
{
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(YamlNode) id_node = NULL;

    g_return_val_if_fail(self != NULL, NULL);

    if (!clawt_is_valid_id(id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a usable trigger id: ids may hold only "
                    "lowercase letters, digits, '-' and '_', and must not "
                    "start with punctuation", id != NULL ? id : "");
        return NULL;
    }

    if (clawt_config_get_trigger(self, id) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "a trigger called '%s' already exists", id);
        return NULL;
    }

    entry = yaml_node_new_mapping(NULL);
    id_node = yaml_node_new_string(id);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), "id", id_node);
    if (!clawt_config_list_add(self->root, "triggers", entry, error))
        return NULL;

    reload_triggers(self);

    return clawt_config_get_trigger(self, id);
}

gboolean
clawt_config_remove_trigger(ClawtConfig *self, const gchar *id)
{
    YamlNode *list;
    YamlSequence *sequence;
    guint i;
    guint length;

    g_return_val_if_fail(self != NULL, FALSE);

    if (id == NULL)
        return FALSE;

    list = node_at_path(self->root, "triggers", FALSE);

    if (list == NULL || yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
        return FALSE;

    sequence = yaml_node_get_sequence(list);
    length = yaml_sequence_get_length(sequence);

    for (i = 0; i < length; i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);
        YamlMapping *mapping;

        if (element == NULL ||
            yaml_node_get_node_type(element) != YAML_NODE_MAPPING)
            continue;

        mapping = yaml_node_get_mapping(element);

        if (g_strcmp0(member_string(mapping, "id"), id) != 0)
            continue;

        yaml_sequence_remove_element(sequence, i);
        reload_triggers(self);
        return TRUE;
    }

    return FALSE;
}

/* ── Projects ────────────────────────────────────────────────────── */

void
clawt_project_spec_free(ClawtProjectSpec *self)
{
    if (self == NULL)
        return;

    g_free(self->id);
    g_free(self->name);
    g_free(self->directory);
    g_free(self->goal);
    g_free(self->review_by);
    g_strfreev(self->agents);
    g_free(self);
}

gchar *
clawt_project_spec_brief(ClawtProjectSpec *self)
{
    const gchar *name;

    g_return_val_if_fail(self != NULL, NULL);

    name = (self->name != NULL && *self->name != '\0') ? self->name
                                                       : self->id;

    if (self->goal != NULL && *self->goal != '\0')
        return g_strdup_printf("This task is part of the project %s (%s). "
                               "Its goal: %s", name, self->id, self->goal);

    return g_strdup_printf("This task is part of the project %s (%s).",
                           name, self->id);
}

gboolean
clawt_project_spec_has_agent(ClawtProjectSpec *self, const gchar *agent_id)
{
    g_return_val_if_fail(self != NULL, FALSE);

    if (self->agents == NULL || self->agents[0] == NULL)
        return TRUE;

    return agent_id != NULL &&
           g_strv_contains((const gchar * const *)self->agents, agent_id);
}

static YamlNode *
project_node(ClawtConfig *self, const gchar *project_id)
{
    YamlNode *projects = node_at_path(self->root, "projects", FALSE);
    YamlSequence *sequence;
    guint i;

    if (project_id == NULL || projects == NULL ||
        yaml_node_get_node_type(projects) != YAML_NODE_SEQUENCE)
        return NULL;

    sequence = yaml_node_get_sequence(projects);

    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) == YAML_NODE_MAPPING &&
            g_strcmp0(member_string(yaml_node_get_mapping(element), "id"),
                      project_id) == 0)
            return element;
    }

    return NULL;
}

/* One entry as a spec, the schema's defaults filled in. */
static ClawtProjectSpec *
project_from_node(YamlNode *entry)
{
    YamlMapping *mapping = yaml_node_get_mapping(entry);
    ClawtProjectSpec *spec = g_new0(ClawtProjectSpec, 1);
    const gchar *directory = member_string(mapping, "directory");
    YamlNode *node;

    spec->id = g_strdup(member_string(mapping, "id"));
    spec->name = g_strdup(member_string(mapping, "name"));
    spec->directory = (directory != NULL) ? clawt_expand_path(directory)
                                          : NULL;
    spec->goal = g_strdup(member_string(mapping, "goal"));
    spec->review_by = g_strdup(member_string(mapping, "review_by"));
    spec->agents = node_to_strv(yaml_mapping_get_member(mapping, "agents"));

    node = yaml_mapping_get_member(mapping, "monthly_budget_usd");
    spec->monthly_budget_usd = (node != NULL)
        ? MAX(yaml_node_get_double(node), 0.0) : 0.0;

    node = yaml_mapping_get_member(mapping, "budget_warn_percent");
    spec->budget_warn_percent = (node != NULL)
        ? (gint)CLAMP(yaml_node_get_int(node), 1, 100) : 80;

    node = yaml_mapping_get_member(mapping, "budget_hard_stop");
    spec->budget_hard_stop = (node != NULL) && node_to_boolean(node);

    node = yaml_mapping_get_member(mapping, "venture_repo_id");
    spec->venture_repo_id = (node != NULL) ? MAX(yaml_node_get_int(node), 0) : 0;

    node = yaml_mapping_get_member(mapping, "venture_milestone_id");
    spec->venture_milestone_id = (node != NULL)
        ? MAX(yaml_node_get_int(node), 0) : 0;

    node = yaml_mapping_get_member(mapping, "venture_goal_id");
    spec->venture_goal_id = (node != NULL)
        ? MAX(yaml_node_get_int(node), 0) : 0;

    return spec;
}

GPtrArray *
clawt_config_get_projects(ClawtConfig *self)
{
    GPtrArray *out;
    YamlNode *projects;
    YamlSequence *sequence;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    out = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_project_spec_free);
    projects = node_at_path(self->root, "projects", FALSE);

    if (projects == NULL ||
        yaml_node_get_node_type(projects) != YAML_NODE_SEQUENCE)
        return out;

    sequence = yaml_node_get_sequence(projects);

    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *entry = yaml_sequence_get_element(sequence, i);

        if (entry == NULL ||
            yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
            continue;

        /* Unaddressable, so skipped, as a team without an id is. */
        if (member_string(yaml_node_get_mapping(entry), "id") == NULL) {
            g_warning("projects[%u]: no id, so this project is ignored", i);
            continue;
        }

        g_ptr_array_add(out, project_from_node(entry));
    }

    return out;
}

ClawtProjectSpec *
clawt_config_get_project(ClawtConfig *self, const gchar *project_id)
{
    YamlNode *entry;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);

    entry = project_node(self, project_id);

    return (entry != NULL) ? project_from_node(entry) : NULL;
}

gboolean
clawt_config_add_project(ClawtConfig  *self,
                         const gchar  *project_id,
                         GError      **error)
{
    g_autoptr(YamlNode) entry = NULL;
    g_autoptr(YamlNode) id_node = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    if (!clawt_is_valid_id(project_id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a usable project id: ids may hold only "
                    "lowercase letters, digits, '-' and '_', and must not "
                    "start with punctuation",
                    project_id != NULL ? project_id : "");
        return FALSE;
    }

    if (project_node(self, project_id) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "a project called '%s' already exists", project_id);
        return FALSE;
    }

    entry = yaml_node_new_mapping(NULL);
    id_node = yaml_node_new_string(project_id);
    yaml_mapping_set_member(yaml_node_get_mapping(entry), "id", id_node);
    if (!clawt_config_list_add(self->root, "projects", entry, error))
        return FALSE;

    return TRUE;
}

gboolean
clawt_config_set_project_value(ClawtConfig  *self,
                               const gchar  *project_id,
                               const gchar  *key,
                               const gchar  *value,
                               GError      **error)
{
    YamlNode *entry;
    g_autoptr(YamlNode) node = NULL;
    g_autofree gchar *schema_key = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(key != NULL, FALSE);

    entry = project_node(self, project_id);

    if (entry == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no project called '%s'",
                    project_id != NULL ? project_id : "");
        return FALSE;
    }

    /* Tasks name a project by its id; renaming is not a field edit. */
    if (g_strcmp0(key, "id") == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "a project's id cannot be changed");
        return FALSE;
    }

    if (value == NULL || *value == '\0') {
        yaml_mapping_remove_member(yaml_node_get_mapping(entry), key);
        return TRUE;
    }

    /*
     * Judged as the schema says first, by the check every other setting
     * has: a hard stop given as `on` was saved as false and reported as
     * saved, and a cap somebody believes is on is worse than none.
     */
    schema_key = g_strdup_printf("projects.%s", key);
    if (!clawt_config_schema_check_text(clawt_config_schema_lookup(schema_key),
                                        key, value, error))
        return FALSE;

    /*
     * A relative one would be read against the daemon's own directory,
     * which is nobody's repository: the project then matched no task and
     * its brief, reviewer and budget applied to none, in silence.  One
     * below the home directory is stored as it was given: whoever reads
     * it expands it, as they do one written by hand.
     */
    if (g_strcmp0(key, "directory") == 0 && !g_path_is_absolute(value) &&
        g_strcmp0(value, "~") != 0 && !g_str_has_prefix(value, "~/")) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a full path: a project's directory starts "
                    "with / or ~/ (it is a path on the daemon's machine)",
                    value);
        return FALSE;
    }

    /* Typed as the schema says, so the file reads as it would by hand. */
    if (g_strcmp0(key, "monthly_budget_usd") == 0) {
        gdouble amount = g_ascii_strtod(value, NULL);

        if (amount < 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "'%s' is not an amount of dollars", value);
            return FALSE;
        }

        node = yaml_node_new_double(amount);
    } else if (g_strcmp0(key, "budget_warn_percent") == 0) {
        gint64 percent = g_ascii_strtoll(value, NULL, 10);

        if (percent < 1 || percent > 100) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "budget_warn_percent is a percentage, 1 to 100");
            return FALSE;
        }

        node = yaml_node_new_int(percent);
    } else if (g_strcmp0(key, "venture_repo_id") == 0 ||
               g_strcmp0(key, "venture_milestone_id") == 0 ||
               g_strcmp0(key, "venture_goal_id") == 0) {
        gchar *end = NULL;
        gint64 id = g_ascii_strtoll(value, &end, 10);

        if (end == value || *end != '\0' || id < 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "%s is a VENTURE record id, or 0", key);
            return FALSE;
        }

        node = yaml_node_new_int(id);
    } else if (g_strcmp0(key, "budget_hard_stop") == 0) {
        node = yaml_node_new_boolean(string_to_boolean(value, FALSE));
    } else if (g_strcmp0(key, "agents") == 0) {
        g_auto(GStrv) ids = g_strsplit_set(value, ", ", -1);
        guint i;

        node = yaml_node_new_sequence(NULL);
        for (i = 0; ids[i] != NULL; i++) {
            if (*ids[i] != '\0')
                yaml_sequence_add_string_element(yaml_node_get_sequence(node),
                                                 ids[i]);
        }
    } else if (g_strcmp0(key, "name") == 0 || g_strcmp0(key, "directory") == 0 ||
               g_strcmp0(key, "goal") == 0 || g_strcmp0(key, "review_by") == 0) {
        node = yaml_node_new_string(value);
    } else {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "projects have no field '%s'", key);
        return FALSE;
    }

    yaml_mapping_set_member(yaml_node_get_mapping(entry), key, node);
    apply_schema_comment(yaml_mapping_get_member(yaml_node_get_mapping(entry),
                                                 key), schema_key);

    return TRUE;
}

gboolean
clawt_config_remove_project(ClawtConfig *self, const gchar *project_id)
{
    YamlNode *projects;
    YamlSequence *sequence;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), FALSE);

    projects = node_at_path(self->root, "projects", FALSE);

    if (project_id == NULL || projects == NULL ||
        yaml_node_get_node_type(projects) != YAML_NODE_SEQUENCE)
        return FALSE;

    sequence = yaml_node_get_sequence(projects);

    for (i = 0; i < yaml_sequence_get_length(sequence); i++) {
        YamlNode *element = yaml_sequence_get_element(sequence, i);

        if (yaml_node_get_node_type(element) == YAML_NODE_MAPPING &&
            g_strcmp0(member_string(yaml_node_get_mapping(element), "id"),
                      project_id) == 0) {
            yaml_sequence_remove_element(sequence, i);
            return TRUE;
        }
    }

    return FALSE;
}

/* ── What a connector's relay is told ────────────────────────────── */

/* The mapping called @name in @root, made when it is not there. */
static YamlMapping *
relay_section(YamlMapping *root, const gchar *name)
{
    YamlNode *node = yaml_mapping_get_member(root, name);

    if (node == NULL) {
        g_autoptr(YamlNode) fresh = yaml_node_new_mapping(NULL);

        yaml_mapping_set_member(root, name, fresh);
        node = yaml_mapping_get_member(root, name);
    }

    return yaml_node_get_mapping(node);
}

/*
 * Takes every key that holds a secret out of @mapping, at any depth.
 */
static void
relay_strip_secrets(YamlMapping *mapping)
{
    g_autoptr(GList) members = yaml_mapping_get_members(mapping);
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    GList *l;
    guint i;

    /* Copied: removing a member frees the name it was listed by. */
    for (l = members; l != NULL; l = l->next)
        g_ptr_array_add(names, g_strdup(l->data));

    for (i = 0; i < names->len; i++) {
        const gchar *name = g_ptr_array_index(names, i);
        g_autofree gchar *key = g_strconcat("integrations.", name, NULL);
        const ClawtSchemaEntry *entry = clawt_config_schema_lookup(key);
        YamlNode *node;

        if (entry != NULL && entry->type == CLAWT_SCHEMA_SECRET) {
            yaml_mapping_remove_member(mapping, name);
            continue;
        }

        node = yaml_mapping_get_member(mapping, name);
        if (node == NULL)
            continue;

        if (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) {
            relay_strip_secrets(yaml_node_get_mapping(node));
        } else if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
            YamlSequence *list = yaml_node_get_sequence(node);
            guint n;

            for (n = 0; n < yaml_sequence_get_length(list); n++) {
                YamlNode *element = yaml_sequence_get_element(list, n);

                if (element != NULL &&
                    yaml_node_get_node_type(element) == YAML_NODE_MAPPING)
                    relay_strip_secrets(yaml_node_get_mapping(element));
            }
        }
    }
}

/*
 * One connector for one agent: scoped to it by name, whatever scope it
 * came by, with nobody else's overrides, and without the keys that hold a
 * secret.  The relay reads its credential from the connector's own file.
 */
static YamlNode *
relay_connector(ClawtIntegrationConfig *instance, const gchar *agent_id)
{
    YamlNode *copy = yaml_node_copy(instance->node);
    YamlMapping *mapping = yaml_node_get_mapping(copy);
    g_autoptr(YamlNode) agents = yaml_node_new_sequence(NULL);
    YamlNode *overrides;

    overrides = yaml_mapping_get_member(mapping, "per_agent");
    if (overrides != NULL) {
        YamlNode *mine =
            yaml_node_get_node_type(overrides) == YAML_NODE_MAPPING
            ? yaml_mapping_get_member(yaml_node_get_mapping(overrides),
                                      agent_id) : NULL;
        g_autoptr(YamlNode) own = (mine != NULL) ? yaml_node_copy(mine)
                                                 : NULL;

        /* Out before the keys are judged: an agent's id is not one. */
        yaml_mapping_remove_member(mapping, "per_agent");
        relay_strip_secrets(mapping);
        if (own != NULL) {
            if (yaml_node_get_node_type(own) == YAML_NODE_MAPPING)
                relay_strip_secrets(yaml_node_get_mapping(own));
            yaml_mapping_set_member(relay_section(mapping, "per_agent"),
                                    agent_id, own);
        }
    } else {
        relay_strip_secrets(mapping);
    }

    /* `env` is an mcp server's; a relay reads none, and one holds keys. */
    yaml_mapping_remove_member(mapping, "env");
    yaml_mapping_remove_member(mapping, "teams");
    yaml_mapping_set_string_member(mapping, "name", instance->name);
    yaml_mapping_set_string_member(mapping, "scope", "selected");
    yaml_sequence_add_string_element(yaml_node_get_sequence(agents),
                                     agent_id);
    yaml_mapping_set_member(mapping, "agents", agents);

    return copy;
}

gchar *
clawt_config_dup_relay_yaml(ClawtConfig *self, ClawtAgentConfig *agent)
{
    static const gchar *const paths[] = {
        "daemon.state_dir", "daemon.socket", "secrets.dir", "connectors.dir"
    };
    static const gchar *const numbers[] = {
        "connectors.max_result_bytes", "connectors.directory_min_tools",
        "connectors.directory_min_chars"
    };
    g_autoptr(YamlNode) root = yaml_node_new_mapping(NULL);
    g_autoptr(YamlNode) integrations = yaml_node_new_sequence(NULL);
    g_autoptr(YamlNode) agents = yaml_node_new_sequence(NULL);
    g_autoptr(YamlNode) one = yaml_node_new_mapping(NULL);
    g_autoptr(YamlGenerator) generator = yaml_generator_new();
    g_autoptr(GPtrArray) bindings = NULL;
    YamlMapping *top = yaml_node_get_mapping(root);
    const gchar *agent_id;
    const gchar *provider;
    guint i;

    g_return_val_if_fail(CLAWT_IS_CONFIG(self), NULL);
    g_return_val_if_fail(agent != NULL, NULL);

    agent_id = clawt_agent_config_get_id(agent);

    for (i = 0; i < G_N_ELEMENTS(paths); i++) {
        g_auto(GStrv) parts = g_strsplit(paths[i], ".", 2);
        g_autofree gchar *value = clawt_config_get_path_value(self, paths[i]);

        if (value != NULL && *value != '\0')
            yaml_mapping_set_string_member(relay_section(top, parts[0]),
                                           parts[1], value);
    }

    for (i = 0; i < G_N_ELEMENTS(numbers); i++) {
        g_auto(GStrv) parts = g_strsplit(numbers[i], ".", 2);

        yaml_mapping_set_int_member(relay_section(top, parts[0]), parts[1],
                                    clawt_config_get_int(self, numbers[i]));
    }

    bindings = clawt_integration_resolve_for_agent(self, agent);
    for (i = 0; i < bindings->len; i++) {
        ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);
        ClawtIntegrationConfig *instance = clawt_config_get_integration(
            self, clawt_integration_binding_get_name(binding));
        g_autoptr(YamlNode) node = NULL;

        if (instance == NULL ||
            g_strcmp0(clawt_integration_binding_get_info(binding)->id,
                      "connector") != 0)
            continue;

        node = relay_connector(instance, agent_id);
        yaml_sequence_add_element(yaml_node_get_sequence(integrations),
                                  node);
    }
    yaml_mapping_set_member(top, "integrations", integrations);

    yaml_mapping_set_string_member(yaml_node_get_mapping(one), "id",
                                   agent_id);
    provider = clawt_agent_config_get_string(agent, "model.provider");
    if (provider != NULL)
        yaml_mapping_set_string_member(
            relay_section(yaml_node_get_mapping(one), "model"), "provider",
            provider);
    yaml_sequence_add_element(yaml_node_get_sequence(agents), one);
    yaml_mapping_set_member(top, "agents", agents);

    yaml_generator_set_root(generator, root);
    return yaml_generator_to_data(generator, NULL, NULL);
}
