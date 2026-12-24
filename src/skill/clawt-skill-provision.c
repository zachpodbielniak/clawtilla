/*
 * clawt-skill-provision.c - Putting an agent's skills where its CLI looks
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "skill/clawt-skill-provision.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libreclaw.h>
#include <ai-glib.h>

/*
 * Which registry origin each of libreclaw's CLI backends is, and
 * whether it takes a manifest rather than a symlink.
 *
 * Two columns and nothing more, because everything else -- the actual
 * directories -- is asked of the registry.  The first column exists
 * because libreclaw and ai-glib name the same harnesses differently and
 * neither library has the other's spelling; the second is clawtilla's
 * own decision, recorded once.
 *
 * The keys are what lc_provider_type_normalize() returns, so an agent
 * configured for something libreclaw does not drive lands here as
 * whatever libreclaw is actually going to run for it.
 */
static const struct {
    const gchar *normalized;
    const gchar *origin;
    gboolean     manifest;
} PROVIDER_ORIGINS[] = {
    { "claude-code",  "claude",      FALSE },

    /* The same CLI in a tmux pane, so the same directories. */
    { "claude-tmux",  "claude",      FALSE },

    { "opencode",     "opencode",    FALSE },
    { "grok-build",   "grok",        FALSE },
    { "cursor",       "cursor",      FALSE },

    /*
     * Antigravity gets `.agents/skills.json`, not a link.
     *
     * Its documentation describes a customization root with an explicit
     * `entries[].path` indirection and says nothing at all about
     * symlinks; a link there might work today and stop working on the
     * next release, and the failure would be a skill that quietly is
     * not loaded.  Using the mechanism the vendor built is the durable
     * answer.
     */
    { "antigravity",  "antigravity", TRUE },

    /*
     * Codex has an origin here and no directories behind it, and that
     * is the answer rather than an omission.
     *
     * ai-glib's resource registry declares no paths for codex, and its
     * provider documentation describes none -- `codex exec` takes its
     * whole prompt on stdin, with no separate system-prompt flag and no
     * customization root.  So the registry truthfully answers "nothing"
     * and provisioning does nothing.
     *
     * The row exists precisely so that it does.  Without it codex falls
     * through to "claude" below, which would link every skill into
     * `.claude/skills` inside a codex agent's workspace -- a directory
     * that CLI has never read, holding files nothing loads, and no
     * message anywhere saying so.  An origin that resolves to no paths
     * is a harness with no skills concept; the claude fallback is a
     * claim that it has Claude's.
     */
    { "codex-cli",    "codex",       FALSE },

    /*
     * A generic ACP agent (libreclaw 0.30.0) is whatever program the
     * agent's model.command starts, so there is no customization root to
     * know of.  The origin resolves to no paths, as codex's does, rather
     * than falling through to claude's and linking skills into a
     * `.claude/skills` the program never reads.
     */
    { "acp",          "acp",         FALSE }
};

/*
 * The front-matter key that says a command file is ours.
 *
 * The `.mcp.json` precedent exactly: clawtilla removes only what
 * clawtilla wrote, and the marker is in the artefact rather than in a
 * side record that could disagree with it.  A skill link needs no such
 * marker because where it *points* already says who made it.
 */
#define COMMAND_MARKER "clawtilla-skill"

/* The most of a command file or a skills.json that is read. */
#define PROVISION_FILE_MAX (4 * 1024 * 1024)

const gchar *
clawt_skill_provider_origin(const gchar *provider)
{
    const gchar *normalized;
    gsize i;

    normalized = lc_provider_type_normalize(provider, "clawtilla");

    for (i = 0; i < G_N_ELEMENTS(PROVIDER_ORIGINS); i++) {
        if (g_strcmp0(PROVIDER_ORIGINS[i].normalized, normalized) == 0)
            return PROVIDER_ORIGINS[i].origin;
    }

    /*
     * Reached for a provider libreclaw does not know -- normalize()
     * refuses it (libreclaw 0.30.0) and the agent runs nothing until it
     * is fixed -- or for no provider at all, which is claude-code.
     * claude's directories are the harmless guess for both.
     */
    return "claude";
}

static gboolean
origin_uses_manifest(const gchar *origin)
{
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(PROVIDER_ORIGINS); i++) {
        if (g_strcmp0(PROVIDER_ORIGINS[i].origin, origin) == 0)
            return PROVIDER_ORIGINS[i].manifest;
    }

    return FALSE;
}

/* ── Asking the registry ─────────────────────────────────────────── */

/*
 * Where an origin's project directories sit, relative to whatever
 * workspace it runs in -- `.claude/skills`, `.agents/skills` -- learnt
 * once per origin and kind and kept for the life of the process.
 *
 * The registry can only answer for a working directory it has been
 * given, and giving it one rescans: ai_resource_registry_set_working_
 * directory() walks every project *and* user directory of every origin
 * and reads each resource in them.  Asked per agent, twice (skills and
 * commands), at every render, that was two full scans of the agent's
 * workspace and of the operator's ~/.claude and ~/.agents per agent on
 * the daemon's loop -- the larger share of planning a 50-agent fleet at
 * start, for an answer that is string concatenation.  The layout does
 * not depend on the workspace, so it is asked once, of a registry rooted
 * at a directory that does not exist, which also makes that one scan
 * cheap on the project side.
 *
 * The same order as the registry's own (project directories first), and
 * nothing from outside the root: a user directory is never ours to write
 * into, which is what the containment test below always enforced.
 *
 * Under a lock: provisioning is planned on the daemon's context, but
 * nothing about the answer is tied to it.
 */
#define LAYOUT_ROOT "/nonexistent/clawtilla-provision-layout"

static GMutex layout_lock;
static GHashTable *layouts;     /* "<origin>/<kind>" -> GStrv, under the lock */

static GStrv
project_layout(const gchar *origin, AiResourceKind kind)
{
    g_autofree gchar *key = g_strdup_printf("%s/%d", origin, (gint)kind);
    GStrv layout;

    g_mutex_lock(&layout_lock);

    if (layouts == NULL)
        layouts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        (GDestroyNotify)g_strfreev);

    layout = g_hash_table_lookup(layouts, key);

    if (layout == NULL) {
        g_autoptr(AiResourceRegistry) registry = ai_resource_registry_new();
        g_auto(GStrv) all = NULL;
        g_autoptr(GStrvBuilder) relative = g_strv_builder_new();
        gsize prefix = strlen(LAYOUT_ROOT "/");
        gsize i;

        ai_resource_registry_set_working_directory(registry, LAYOUT_ROOT);
        all = ai_resource_registry_get_search_paths_for_origin(registry,
                                                               origin, kind);

        for (i = 0; all != NULL && all[i] != NULL; i++) {
            if (!clawt_path_is_within(all[i], LAYOUT_ROOT) ||
                strlen(all[i]) <= prefix)
                continue;

            g_strv_builder_add(relative, all[i] + prefix);
        }

        layout = g_strv_builder_end(relative);
        g_hash_table_insert(layouts, g_steal_pointer(&key), layout);
    }

    layout = g_strdupv(layout);
    g_mutex_unlock(&layout_lock);

    return layout;
}

/*
 * The directories this origin searches *inside* @workspace: its project
 * directories, joined to it.  Only those are ours to write into.
 */
static GStrv
paths_for(const gchar    *workspace,
          const gchar    *origin,
          AiResourceKind  kind)
{
    g_auto(GStrv) layout = NULL;
    GPtrArray *out;
    gsize i;

    if (workspace == NULL || origin == NULL)
        return NULL;

    layout = project_layout(origin, kind);
    out = g_ptr_array_new();

    for (i = 0; layout[i] != NULL; i++)
        g_ptr_array_add(out, g_build_filename(workspace, layout[i], NULL));

    if (out->len == 0) {
        g_ptr_array_free(out, TRUE);
        return NULL;
    }

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(out, FALSE);
}

GStrv
clawt_skill_provision_paths(ClawtAgentConfig *agent, gboolean kind_commands)
{
    g_autofree gchar *workspace = NULL;
    const gchar *origin;

    g_return_val_if_fail(agent != NULL, NULL);

    workspace = clawt_agent_config_get_workspace(agent);
    origin = clawt_skill_provider_origin(
        clawt_agent_config_get_string(agent, "model.provider"));

    /*
     * A manifest provider has no directory to link into, and saying so
     * is the point: grok and antigravity have no commands concept at
     * all, and answering with a plausible-looking path would produce a
     * file nothing reads.
     */
    if (kind_commands && origin_uses_manifest(origin))
        return NULL;

    return paths_for(workspace, origin,
                     kind_commands ? AI_RESOURCE_COMMAND : AI_RESOURCE_SKILL);
}

/* ── The whole pass, as it is carried ────────────────────────────── */

struct _ClawtSkillProvisionJob {
    gchar     *workspace;     /* NULL: nothing to do */
    gboolean   follow;        /* links the operator made are his */
    GStrv      roots;         /* every directory a skill may live in */
    gboolean   manifest;      /* the provider reads a manifest, not links */
    GStrv      skill_dirs;
    GStrv      command_dirs;
    GPtrArray *entries;       /* ProvisionEntry, owned; active only */
    GPtrArray *found;         /* warnings so far, owned */
};

/* ── Symlinks ────────────────────────────────────────────────────── */

/*
 * Does @target -- a path somebody else may have written -- point inside
 * the skill library?
 *
 * Canonicalised on both sides before the comparison, per path, which is
 * the same rule clawt_remove_tree() applies to every child it deletes.
 * clawt_path_is_within() is a string test, so
 * `<skills_dir>/../../../.ssh` has `<skills_dir>` as a prefix with a
 * separator after it and answered "inside": a hand-made link spelled
 * that way was counted as one of ours and prune_links() unlinked it.
 * Only the link went, never what it pointed at -- but a path that walks
 * out of the root is the whole reason the root is checked at all, and
 * this file was checking the spelling rather than the place.
 *
 * clawt_canonicalize_missing() rather than realpath(), because a
 * dangling link is a case that has to keep working: it resolves as far
 * as the path exists and re-appends the rest, so a link to a skill
 * directory that has been deleted still resolves into the library.
 */
static gboolean
points_into_root(const gchar *target, const gchar *skills_dir)
{
    g_autofree gchar *resolved = NULL;
    g_autofree gchar *root = NULL;
    g_autofree gchar *parent = NULL;
    g_autofree gchar *held_in = NULL;
    g_autofree gchar *entry = NULL;

    if (target == NULL || skills_dir == NULL)
        return FALSE;

    resolved = clawt_canonicalize_missing(target);
    root = clawt_canonicalize_missing(skills_dir);

    if (resolved == NULL || root == NULL)
        return FALSE;

    /*
     * No separate equality test: clawt_path_is_within() already answers
     * TRUE when the two are the same path, and canonicalising both is
     * what makes that comparison mean anything.
     */
    if (clawt_path_is_within(resolved, root))
        return TRUE;

    /*
     * Or an entry *in* the root that is itself a link out of it, as every
     * skill in ~/.agents/skills kept in a dotfiles checkout is: the place
     * is the directory the entry is in, not where the entry leads.
     */
    entry = g_path_get_basename(target);
    if (g_strcmp0(entry, "..") == 0 || g_strcmp0(entry, ".") == 0)
        return FALSE;
    parent = g_path_get_dirname(target);
    held_in = clawt_canonicalize_missing(parent);

    return held_in != NULL && clawt_path_is_within(held_in, root);
}

/*
 * Any of the library's roots: the fleet's skills.dir, the daemon's own
 * bundled directory, and each of skills.extra_dirs.  A link clawtilla made
 * points into one of them, and a root left out here is every link into it
 * looking like somebody's hand-made entry -- never pruned, never replaced,
 * and warned about.  It was the bundled one first and the extra ones after
 * (VENTURE #1001), so the list is the library's own.
 */
static gboolean
points_into_library(const gchar *target, const gchar *const *roots)
{
    guint i;

    for (i = 0; roots != NULL && roots[i] != NULL; i++)
        if (points_into_root(target, roots[i]))
            return TRUE;

    return FALSE;
}

/*
 * A directory of the workspace's that provisioning keeps files in.
 *
 * The agent can write there, so the directory is made and opened by
 * clawt_beneath_*, and every link is read, made and removed relative to
 * the descriptor: a directory on the way that is a link would otherwise
 * have the daemon write, and prune, wherever it leads (VENTURE #1021).
 */
typedef struct {
    const gchar *workspace;
    const gchar *directory;    /* below @workspace, absolute */
    gboolean     follow;       /* clawt_agent_config_follows_links() */
    gint         fd;
} Place;

static gboolean
place_open(Place *place, const ClawtSkillProvisionJob *job,
           const gchar *directory, GError **error)
{
    place->workspace = job->workspace;
    place->directory = directory;
    place->follow = job->follow;

    /* the root itself, which clawt_beneath_mkdir() wants to be there */
    if (!clawt_ensure_dir(job->workspace, 0700, error) ||
        !clawt_beneath_mkdir(job->workspace, directory, job->follow, 0700,
                             error))
        return FALSE;

    place->fd = clawt_beneath_open_dir(job->workspace, directory,
                                       job->follow, error);

    return place->fd >= 0;
}

static void
place_close(Place *place)
{
    if (place->fd >= 0)
        close(place->fd);
    place->fd = -1;
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(Place, place_close)

#define PLACE_INIT { NULL, NULL, FALSE, -1 }

/* The names in it, "." and ".." left out. */
static GPtrArray *
place_names(const Place *place)
{
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *held = g_strdup_printf("/proc/self/fd/%d", place->fd);
    g_autoptr(GDir) dir = g_dir_open(held, 0, NULL);
    const gchar *name;

    while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
        g_ptr_array_add(names, g_strdup(name));

    return names;
}

/* Whether anything has the name, a link counting as itself. */
static gboolean
place_holds(const Place *place, const gchar *name)
{
    struct stat st;

    return fstatat(place->fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

/* What the link @name says, or NULL when it is not one. */
static gchar *
place_link(const Place *place, const gchar *name)
{
    gchar target[4097];
    gssize length = readlinkat(place->fd, name, target, sizeof target - 1);

    if (length < 0)
        return NULL;
    target[length] = '\0';

    return g_strdup(target);
}

/*
 * Is this entry one clawtilla made?
 *
 * Decided by where it points, and deliberately not by a manifest.  A
 * manifest is a second record of the same fact, and this codebase has
 * been bitten before by a record that outlived what it described: a
 * link removed by hand would stay in the manifest for ever, and a link
 * added by hand would never be recognised.  Pointing into the library
 * is a property of the link itself and cannot go stale.
 *
 * A *dangling* link still answers TRUE, which is the case that matters:
 * a broken symlink enumerates as a symlink and is skipped in silence by
 * every reader, so leaving one is leaving a skill that looks installed
 * and loads nothing.
 */
static gboolean
link_is_ours(const Place *place, const gchar *name,
             const gchar *const *skills_dir)
{
    g_autofree gchar *target = place_link(place, name);

    if (target == NULL)
        return FALSE;

    /*
     * Resolved against the link's own directory, not the process's cwd
     * -- which is what a relative symlink target means, and what
     * canonicalising it straight would get wrong.
     */
    if (!g_path_is_absolute(target)) {
        gchar *joined = g_build_filename(place->directory, target, NULL);

        g_free(target);
        target = joined;
    }

    return points_into_library(target, skills_dir);
}

/*
 * Make @name a link to @target, replacing whatever we own there.
 *
 * A link that already exists and points at the right place must not be
 * recreated: provisioning twice has to leave the workspace
 * byte-identical, or every daemon start would look like an edit to
 * whatever is watching the directory.
 */
static gboolean
ensure_link(const Place  *place,
            const gchar  *name,
            const gchar  *target,
            GError      **error)
{
    g_autofree gchar *existing = place_link(place, name);

    if (existing != NULL) {
        if (g_strcmp0(existing, target) == 0)
            return TRUE;

        if (unlinkat(place->fd, name, 0) != 0 && errno != ENOENT) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "could not replace the link at %s/%s: %s",
                        place->directory, name, g_strerror(errno));
            return FALSE;
        }
    }

    if (symlinkat(target, place->fd, name) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not link %s/%s to %s: %s", place->directory, name,
                    target, g_strerror(errno));
        return FALSE;
    }

    return TRUE;
}

/*
 * Take away every link of ours that is not in @wanted.
 *
 * Anything that is not a link of ours is left exactly as it is.  A real
 * directory at one of these paths is somebody's own skill, written into
 * the workspace by hand, and clawtilla deleting it because it was not on
 * a list would be destroying work nobody asked us to manage.
 */
static void
prune_links(const Place        *place,
            const gchar *const *skills_dir,
            GHashTable  *wanted,
            GPtrArray   *warnings)
{
    g_autoptr(GPtrArray) names = place_names(place);
    guint i;

    for (i = 0; i < names->len; i++) {
        const gchar *entry = g_ptr_array_index(names, i);
        g_autofree gchar *path = g_build_filename(place->directory, entry,
                                                  NULL);

        if (!link_is_ours(place, entry, skills_dir)) {
            if (g_hash_table_contains(wanted, entry) && warnings != NULL)
                g_ptr_array_add(warnings, g_strdup_printf(
                    "%s already exists and is not a link clawtilla made, so "
                    "the skill '%s' was not installed there; move it aside "
                    "if you want clawtilla to manage it",
                    path, entry));

            continue;
        }

        if (g_hash_table_contains(wanted, entry))
            continue;

        if (unlinkat(place->fd, entry, 0) != 0 && warnings != NULL)
            g_ptr_array_add(warnings, g_strdup_printf(
                "could not remove the stale skill link %s: %s",
                path, g_strerror(errno)));
    }
}

/*
 * One active skill as a provisioning run needs it, copied when the job
 * is prepared: the link's name, the skill's own name, where it lives and
 * what it says it is for.  See clawt_skill_provision_prepare().
 */
typedef struct {
    gchar *name;          /* the binding's name: the link and the command */
    gchar *skill_name;
    gchar *directory;
    gchar *description;   /* nullable */
} ProvisionEntry;

static void
provision_entry_free(ProvisionEntry *entry)
{
    g_free(entry->name);
    g_free(entry->skill_name);
    g_free(entry->directory);
    g_free(entry->description);
    g_free(entry);
}

/* ── Command files ───────────────────────────────────────────────── */

/*
 * What `/name` expands to.
 *
 * Short on purpose.  The skill's own text is what should be read, and
 * duplicating it here would give the harness two copies to disagree
 * about -- one of which nobody would remember to update.  `$ARGUMENTS`
 * is the one substitution every harness that has commands supports.
 */
static gchar *
render_command(const ProvisionEntry *entry)
{
    /* Quoted as the skill's own front matter is: it is the same prose. */
    g_autofree gchar *description = clawt_skill_quote_scalar(
        entry->description != NULL ? entry->description : "");

    return g_strdup_printf(
        "---\n"
        "description: %s\n"
        "%s: %s\n"
        "argument-hint: \"[what to apply it to]\"\n"
        "---\n"
        "\n"
        "Use your `%s` skill for what follows, reading its SKILL.md first.\n"
        "\n"
        "$ARGUMENTS\n",
        description,
        COMMAND_MARKER, entry->skill_name, entry->skill_name);
}

static gboolean
command_is_ours(const Place *place, const gchar *path)
{
    g_autofree gchar *contents = NULL;
    g_autofree gchar *needle = NULL;

    if (!clawt_beneath_read(place->workspace, path, place->follow,
                            PROVISION_FILE_MAX, &contents, NULL, NULL))
        return FALSE;

    needle = g_strconcat("\n", COMMAND_MARKER, ":", NULL);

    return strstr(contents, needle) != NULL;
}

static gboolean
write_commands(const ClawtSkillProvisionJob *job,
               const gchar  *directory,
               GPtrArray    *entries,
               GPtrArray    *warnings,
               GError      **error)
{
    g_autoptr(GHashTable) wanted = NULL;
    g_autoptr(GPtrArray) names = NULL;
    g_auto(Place) place = PLACE_INIT;
    guint i;

    if (!place_open(&place, job, directory, error))
        return FALSE;

    wanted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    for (i = 0; i < entries->len; i++) {
        const ProvisionEntry *item = g_ptr_array_index(entries, i);
        g_autofree gchar *basename = NULL;
        g_autofree gchar *path = NULL;
        g_autofree gchar *text = NULL;
        g_autofree gchar *existing = NULL;

        basename = g_strconcat(item->name, ".md", NULL);
        path = g_build_filename(directory, basename, NULL);
        g_hash_table_add(wanted, g_strdup(basename));

        if (place_holds(&place, basename) && !command_is_ours(&place, path)) {
            if (warnings != NULL)
                g_ptr_array_add(warnings, g_strdup_printf(
                    "%s already exists and clawtilla did not write it, so "
                    "/%s is left as you have it",
                    path, item->name));

            continue;
        }

        text = render_command(item);

        /*
         * Skipped when it has not changed, so a second provision writes
         * nothing.  A harness watching this directory would otherwise
         * see a change on every daemon start.
         */
        if (clawt_beneath_read(place.workspace, path, place.follow,
                               PROVISION_FILE_MAX, &existing, NULL, NULL) &&
            g_strcmp0(existing, text) == 0)
            continue;

        if (!clawt_beneath_write(place.workspace, path, place.follow, text,
                                 -1, 0600, error))
            return FALSE;
    }

    names = place_names(&place);

    for (i = 0; i < names->len; i++) {
        const gchar *entry = g_ptr_array_index(names, i);
        g_autofree gchar *path = NULL;

        if (g_hash_table_contains(wanted, entry))
            continue;

        path = g_build_filename(directory, entry, NULL);

        if (!command_is_ours(&place, path))
            continue;

        unlinkat(place.fd, entry, 0);
    }

    return TRUE;
}

/* ── The manifest, for antigravity ───────────────────────────────── */

/*
 * `.agents/skills.json`, rewritten the way `.mcp.json` is.
 *
 * Entries pointing into the library are ours and are replaced wholesale;
 * everything else in the file is carried across untouched, because this
 * is a file a person may also have written in.
 */
static gboolean
write_manifest(const ClawtSkillProvisionJob *job,
               const gchar        *directory,
               const gchar *const *skills_dir,
               GPtrArray    *entries,
               GError      **error)
{
    g_autofree gchar *path = NULL;
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonGenerator) generator = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *existing = NULL;
    g_auto(Place) place = PLACE_INIT;
    JsonArray *carried = NULL;
    guint i;

    if (!place_open(&place, job, directory, error))
        return FALSE;

    path = g_build_filename(directory, "skills.json", NULL);
    parser = json_parser_new();

    if (clawt_beneath_read(place.workspace, path, place.follow,
                           PROVISION_FILE_MAX, &existing, NULL, NULL) &&
        json_parser_load_from_data(parser, existing, -1, NULL)) {
        JsonNode *root = json_parser_get_root(parser);

        if (root != NULL && JSON_NODE_HOLDS_OBJECT(root)) {
            JsonObject *object = json_node_get_object(root);

            if (object != NULL && json_object_has_member(object, "entries"))
                carried = json_object_get_array_member(object, "entries");
        }
    }

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "entries");
    json_builder_begin_array(builder);

    for (i = 0; i < entries->len; i++) {
        const ProvisionEntry *item = g_ptr_array_index(entries, i);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "name");
        json_builder_add_string_value(builder, item->skill_name);
        json_builder_set_member_name(builder, "path");
        json_builder_add_string_value(builder, item->directory);
        json_builder_end_object(builder);
    }

    for (i = 0; carried != NULL && i < json_array_get_length(carried); i++) {
        JsonNode *element = json_array_get_element(carried, i);
        JsonObject *object;
        const gchar *entry_path;

        if (element == NULL || !JSON_NODE_HOLDS_OBJECT(element))
            continue;

        object = json_node_get_object(element);

        if (object == NULL)
            continue;

        entry_path = json_object_has_member(object, "path")
                     ? json_object_get_string_member(object, "path") : NULL;

        /*
         * Ours by where it points, exactly as a symlink is -- through
         * the same function, because two answers to one question is how
         * one of them ends up more permissive.  A manifest entry is
         * written by somebody else's CLI, so its `path` gets the same
         * canonicalisation a link target does.
         */
        if (points_into_library(entry_path, skills_dir))
            continue;

        json_builder_add_value(builder, json_node_ref(element));
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    generator = json_generator_new();

    /*
     * json_builder_get_root() copies, and json_generator_set_root()
     * takes its own reference -- so the copy has to be held and dropped
     * here. Passing it straight in leaks one node per manifest write,
     * which is once per agent per start.
     */
    {
        g_autoptr(JsonNode) root = json_builder_get_root(builder);

        json_generator_set_root(generator, root);
    }

    json_generator_set_pretty(generator, TRUE);
    text = json_generator_to_data(generator, NULL);

    if (g_strcmp0(existing, text) == 0)
        return TRUE;

    return clawt_beneath_write(place.workspace, path, place.follow, text, -1,
                               0600, error);
}

/* ── The whole pass ──────────────────────────────────────────────── */

void
clawt_skill_provision_job_free(ClawtSkillProvisionJob *self)
{
    if (self == NULL)
        return;

    g_free(self->workspace);
    g_strfreev(self->roots);
    g_strfreev(self->skill_dirs);
    g_strfreev(self->command_dirs);
    g_clear_pointer(&self->entries, g_ptr_array_unref);
    g_clear_pointer(&self->found, g_ptr_array_unref);
    g_free(self);
}

ClawtSkillProvisionJob *
clawt_skill_provision_prepare(ClawtConfig        *config,
                              ClawtAgentConfig   *agent,
                              ClawtSkillLibrary  *library)
{
    ClawtSkillProvisionJob *job;
    g_autoptr(GPtrArray) bindings = NULL;
    const gchar *skills_dir;
    const gchar *origin;
    guint i;

    g_return_val_if_fail(agent != NULL, NULL);
    g_return_val_if_fail(CLAWT_IS_SKILL_LIBRARY(library), NULL);

    job = g_new0(ClawtSkillProvisionJob, 1);
    job->found = g_ptr_array_new_with_free_func(g_free);

    skills_dir = clawt_skill_library_get_directory(library);
    job->workspace = clawt_agent_config_get_workspace(agent);
    job->follow = clawt_agent_config_follows_links(agent);
    job->roots = clawt_skill_library_get_roots(library);

    if (job->workspace == NULL || skills_dir == NULL) {
        g_clear_pointer(&job->workspace, g_free);
        return job;
    }

    /*
     * Copied, every string the run reads, here on the caller's thread.
     * A binding holds its skill unowned so that it reports the enabled
     * flag as it is now -- and a reload rebuilds the library, freeing
     * every skill, while the run goes on on a worker: it formatted a
     * freed name and took the daemon down (VENTURE #436).  Nothing after
     * this reads the library, the config or the agent's configuration.
     */
    bindings = clawt_skill_resolve_for_agent(config, agent, library);
    job->entries = g_ptr_array_new_with_free_func(
        (GDestroyNotify)provision_entry_free);

    for (i = 0; i < bindings->len; i++) {
        ClawtSkillBinding *binding = g_ptr_array_index(bindings, i);
        ClawtSkill *skill = clawt_skill_binding_get_skill(binding);
        ProvisionEntry *entry;

        if (!clawt_skill_binding_is_active(binding))
            continue;

        entry = g_new0(ProvisionEntry, 1);
        entry->name = g_strdup(clawt_skill_binding_get_name(binding));
        entry->skill_name = g_strdup(clawt_skill_get_name(skill));
        entry->directory = g_strdup(clawt_skill_get_directory(skill));
        entry->description = g_strdup(clawt_skill_get_description(skill));
        g_ptr_array_add(job->entries, entry);
    }

    {
        g_autoptr(GPtrArray) resolution =
            clawt_skill_bindings_warnings(
                bindings, clawt_agent_config_get_id(agent));

        for (i = 0; i < resolution->len; i++)
            g_ptr_array_add(job->found,
                            g_strdup(g_ptr_array_index(resolution, i)));
    }

    origin = clawt_skill_provider_origin(
        clawt_agent_config_get_string(agent, "model.provider"));
    job->manifest = origin_uses_manifest(origin);
    job->skill_dirs = clawt_skill_provision_paths(agent, FALSE);
    job->command_dirs = clawt_skill_provision_paths(agent, TRUE);

    if (job->skill_dirs == NULL || job->skill_dirs[0] == NULL)
        g_clear_pointer(&job->workspace, g_free);

    return job;
}

gboolean
clawt_skill_provision_run(ClawtSkillProvisionJob  *job,
                          GPtrArray              **warnings,
                          GError                 **error)
{
    g_autoptr(GHashTable) wanted = NULL;
    g_auto(Place) place = PLACE_INIT;
    const gchar *const *roots;
    guint i;

    g_return_val_if_fail(job != NULL, FALSE);

    roots = (const gchar *const *)job->roots;

    if (job->workspace == NULL)
        goto done;

    if (job->manifest) {
        /*
         * The manifest lives beside the directory the registry named,
         * derived from it rather than written down: `.agents/skills`
         * is the search path, `.agents/skills.json` is the file.  One
         * source of truth for both.
         */
        g_autofree gchar *parent = g_path_get_dirname(job->skill_dirs[0]);

        if (!write_manifest(job, parent, roots, job->entries, error))
            return FALSE;

        goto done;
    }

    if (!place_open(&place, job, job->skill_dirs[0], error))
        return FALSE;

    wanted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    for (i = 0; i < job->entries->len; i++) {
        const ProvisionEntry *item = g_ptr_array_index(job->entries, i);

        g_hash_table_add(wanted, g_strdup(item->name));

        /*
         * A real directory here is somebody's work and is never
         * replaced.  prune_links() reports it; this only has to not
         * clobber it.
         */
        if (place_holds(&place, item->name) &&
            !link_is_ours(&place, item->name, roots))
            continue;

        if (!ensure_link(&place, item->name, item->directory, error))
            return FALSE;
    }

    prune_links(&place, roots, wanted, job->found);

    if (job->command_dirs != NULL && job->command_dirs[0] != NULL) {
        if (!write_commands(job, job->command_dirs[0], job->entries, job->found,
                            error))
            return FALSE;
    }

done:
    if (warnings != NULL) {
        *warnings = g_steal_pointer(&job->found);
        job->found = g_ptr_array_new_with_free_func(g_free);
    }

    return TRUE;
}

gchar *
clawt_skill_provision_warnings_unsaid(const gchar *agent_id,
                                      GPtrArray   *warnings)
{
    static GMutex lock;
    static GHashTable *said = NULL;   /* "agent\nwarning", process-wide */
    GString *line = NULL;
    guint i;

    g_return_val_if_fail(agent_id != NULL, NULL);

    if (warnings == NULL || warnings->len == 0)
        return NULL;

    /* any thread: provisioning runs on the store writer */
    g_mutex_lock(&lock);
    if (said == NULL)
        said = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    for (i = 0; i < warnings->len; i++) {
        const gchar *warning = g_ptr_array_index(warnings, i);
        gchar *key = g_strconcat(agent_id, "\n", warning, NULL);

        if (g_hash_table_contains(said, key)) {
            g_free(key);
            continue;
        }
        g_hash_table_add(said, key);

        if (line == NULL)
            line = g_string_new(NULL);
        else
            g_string_append(line, "; ");
        g_string_append(line, warning);
    }
    g_mutex_unlock(&lock);

    if (line == NULL)
        return NULL;

    g_string_prepend(line, ": ");
    g_string_prepend(line, agent_id);
    g_string_prepend(line, "skills: ");

    return g_string_free(line, FALSE);
}

gboolean
clawt_skill_provision(ClawtConfig        *config,
                      ClawtAgentConfig   *agent,
                      ClawtSkillLibrary  *library,
                      GPtrArray         **warnings,
                      GError            **error)
{
    ClawtSkillProvisionJob *job;
    gboolean done;

    g_return_val_if_fail(agent != NULL, FALSE);
    g_return_val_if_fail(CLAWT_IS_SKILL_LIBRARY(library), FALSE);

    job = clawt_skill_provision_prepare(config, agent, library);
    done = clawt_skill_provision_run(job, warnings, error);
    clawt_skill_provision_job_free(job);

    return done;
}

gchar *
clawt_skill_provision_describe(GPtrArray *bindings)
{
    g_autoptr(GString) out = NULL;
    guint active = 0;
    guint i;

    out = g_string_new("* Your skills\n\n");

    for (i = 0; bindings != NULL && i < bindings->len; i++) {
        if (clawt_skill_binding_is_active(g_ptr_array_index(bindings, i)))
            active++;
    }

    if (active == 0) {
        /*
         * Said rather than left blank.  An empty section reads as
         * "clawtilla has not worked this out yet", and an agent that
         * suspects it has procedures it cannot see will go looking for
         * them instead of doing the work.
         */
        g_string_append(out,
            "You have none. Nothing in this fleet has written a procedure\n"
            "for you to follow, so work from your own files and what you\n"
            "are asked.\n");

        return g_string_free(g_steal_pointer(&out), FALSE);
    }

    g_string_append(out,
        "Procedures written for you to follow. Read the whole SKILL.md\n"
        "before working from one -- the description below is the summary\n"
        "you are shown, not the procedure.\n\n");

    for (i = 0; i < bindings->len; i++) {
        ClawtSkillBinding *binding = g_ptr_array_index(bindings, i);
        ClawtSkill *skill;
        const gchar *description;

        if (!clawt_skill_binding_is_active(binding))
            continue;

        skill = clawt_skill_binding_get_skill(binding);
        description = clawt_skill_get_description(skill);

        g_string_append_printf(out, "- ~%s~ -- %s\n",
                               clawt_skill_get_name(skill),
                               description != NULL ? description : "");
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}
