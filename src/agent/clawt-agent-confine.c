/*
 * clawt-agent-confine.c - Putting an agent's own CLI in a sandbox
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "agent/clawt-agent-confine.h"
#include "config/clawt-config-private.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <libreclaw.h>
#include <ai-glib.h>

gboolean
clawt_agent_confine_wanted(ClawtAgentConfig *config)
{
    g_return_val_if_fail(config != NULL, FALSE);

    return clawt_agent_config_get_enum(config, "runtime.confine") ==
           CLAWT_RUNTIME_CONFINE_BWRAP;
}

gboolean
clawt_agent_confine_tools_wanted(ClawtAgentConfig *config)
{
    g_return_val_if_fail(config != NULL, FALSE);

    return clawt_agent_config_get_boolean(config, "computer.confine_tools");
}

/* Whether nothing stands between this agent and the machine. */
static gboolean
has_no_wall(ClawtAgentConfig *config)
{
    const gchar *shared;

    /* Its own process, or its own file tools, behind a wall. */
    if (clawt_agent_confine_wanted(config) ||
        clawt_agent_confine_tools_wanted(config))
        return FALSE;

    /* Somebody else's computer: what that is, is theirs to change. */
    shared = clawt_agent_config_get_string(config, "computer.use");
    if (shared != NULL && *shared != '\0')
        return FALSE;

    /*
     * And its computer, which writes in the same workspace.  Every value
     * by name, so a new kind of computer is a decision made here and not
     * the permissive answer by default.
     */
    switch ((ClawtComputerType)clawt_agent_config_get_enum(
                config, "computer.type")) {
    case CLAWT_COMPUTER_NONE:
    case CLAWT_COMPUTER_SSH:
        return TRUE;
    case CLAWT_COMPUTER_HOST:
    case CLAWT_COMPUTER_DISPLAY:
        return clawt_agent_config_get_enum(config, "computer.host.confine") !=
               CLAWT_CONFINE_BWRAP;
    case CLAWT_COMPUTER_CONTAINER:
    case CLAWT_COMPUTER_VM:
    case CLAWT_COMPUTER_DISTROBOX:
        return FALSE;
    }

    return FALSE;
}

/*
 * Defined in clawt-config.c, and not a header symbol: a scope warning
 * belongs to whoever reads the mounts to use them, not to a question.
 */
void clawt_config_mount_warnings_push(void);
void clawt_config_mount_warnings_pop(void);

/* A directory and every one above it, by device and inode. */
static GArray *
lineage(const gchar *path)
{
    GArray *out = g_array_new(FALSE, TRUE, sizeof(struct stat));
    g_autofree gchar *at = clawt_canonicalize_missing(path);

    while (at != NULL) {
        struct stat st = { 0 };
        gchar *up;

        if (stat(at, &st) == 0)
            g_array_append_val(out, st);
        if (g_strcmp0(at, "/") == 0)
            break;

        up = g_path_get_dirname(at);
        g_free(at);
        at = up;
    }

    return out;
}

/* Whether @path is one of the directories in @line, however spelled. */
static gboolean
is_in_line(GArray *line, const gchar *path)
{
    struct stat st;
    guint i;

    if (path == NULL || stat(path, &st) != 0)
        return FALSE;

    for (i = 0; i < line->len; i++) {
        const struct stat *one = &g_array_index(line, struct stat, i);

        if (one->st_dev == st.st_dev && one->st_ino == st.st_ino)
            return TRUE;
    }

    return FALSE;
}

/* An agent behind a wall and one directory it can write in. */
typedef struct {
    ClawtAgentConfig *agent;    /* not owned: compared, never read */
    gchar            *path;
} WalledPath;

/*
 * Every directory the fleet's walled agents can write in, as configured.
 * Kept on the configuration until anything in one is edited: asked again
 * for each agent, it made a fleet render take the square of the fleet's
 * size, 250000 agents read for 500 (VENTURE #1032).  Only the names are
 * kept.  What is at each is looked at every time.
 */
typedef struct {
    guint   edits;              /* clawt_config_edits() when it was made */
    GArray *paths;              /* WalledPath */
} WalledPaths;

static void
walled_path_clear(gpointer data)
{
    g_free(((WalledPath *)data)->path);
}

static void
walled_paths_free(gpointer data)
{
    WalledPaths *walled = data;

    g_array_unref(walled->paths);
    g_free(walled);
}

/* Takes @path, and leaves NULL out. */
static void
walled_paths_add(WalledPaths *walled, ClawtAgentConfig *agent, gchar *path)
{
    WalledPath one = { agent, path };

    if (path != NULL)
        g_array_append_val(walled->paths, one);
}

/*
 * The sources in @mounts that let @agent write.  With @any_mode a
 * read-only one does as well: a host computer's mounts are its allowed
 * paths, whatever their mode.
 */
static void
walled_paths_add_mounts(WalledPaths *walled, ClawtAgentConfig *agent,
                        GPtrArray *mounts, const gchar *id,
                        const gchar *team, gboolean scoped,
                        gboolean any_mode)
{
    guint i;

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        ClawtMountType type = clawt_mount_get_mount_type(mount);

        if (type == CLAWT_MOUNT_VOLUME || type == CLAWT_MOUNT_TMPFS ||
            (!any_mode &&
             clawt_mount_get_mode(mount) != CLAWT_MOUNT_MODE_RW) ||
            (scoped && !clawt_mount_covers(mount, id, team)))
            continue;

        walled_paths_add(walled, agent,
                         clawt_expand_path(clawt_mount_get_source(mount)));
    }
}

/* Reads the fleet once for them. */
static WalledPaths *
walled_paths_new(ClawtConfig *fleet)
{
    WalledPaths *walled = g_new0(WalledPaths, 1);
    GPtrArray *agents = clawt_config_get_agents(fleet);
    g_autoptr(GPtrArray) defaults = NULL;
    guint i;

    walled->edits = clawt_config_edits();
    walled->paths = g_array_new(FALSE, FALSE, sizeof(WalledPath));
    g_array_set_clear_func(walled->paths, walled_path_clear);

    clawt_config_mount_warnings_push();
    defaults = clawt_config_get_default_mounts(fleet);

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(agents, i);
        g_autoptr(GPtrArray) mounts = NULL;
        gboolean host;
        gint type;

        if (has_no_wall(agent))
            continue;

        type = clawt_agent_config_get_enum(agent, "computer.type");
        host = type == CLAWT_COMPUTER_HOST || type == CLAWT_COMPUTER_DISPLAY;

        walled_paths_add(walled, agent,
                         clawt_agent_config_get_workspace(agent));

        mounts = clawt_agent_config_get_mounts(agent);
        walled_paths_add_mounts(walled, agent, mounts, NULL, NULL, FALSE,
                                host);

        /* The directories a host computer's commands may use. */
        if (host) {
            g_auto(GStrv) allow = clawt_agent_config_get_string_list(
                agent, "computer.host.allow_paths");
            guint n;

            walled_paths_add(walled, agent,
                             clawt_expand_path(clawt_agent_config_get_string(
                                 agent, "computer.host.root")));
            for (n = 0; allow != NULL && allow[n] != NULL; n++)
                walled_paths_add(walled, agent, clawt_expand_path(allow[n]));
        }

        if (clawt_computer_type_takes_mounts(type) &&
            clawt_agent_config_get_boolean(agent, "computer.default_mounts"))
            walled_paths_add_mounts(
                walled, agent, defaults, clawt_agent_config_get_id(agent),
                clawt_agent_config_get_string(agent, "team"), TRUE, FALSE);
    }

    clawt_config_mount_warnings_pop();

    return walled;
}

/* The fleet's, made again when a configuration was edited since. */
static WalledPaths *
walled_paths_get(ClawtConfig *fleet)
{
    WalledPaths *walled = g_object_get_data(G_OBJECT(fleet),
                                            "clawt-walled-paths");

    if (walled != NULL && walled->edits == clawt_config_edits())
        return walled;

    walled = walled_paths_new(fleet);
    g_object_set_data_full(G_OBJECT(fleet), "clawt-walled-paths", walled,
                           walled_paths_free);

    return walled;
}

/*
 * Whether an agent behind a wall can write in @config's workspace: it is
 * its workspace too, or is inside it, or inside a directory mounted
 * writable for it.  What such an agent leaves there is read for this one,
 * and written back where both can see it.
 */
static gboolean
is_shared_with_a_walled_one(ClawtAgentConfig *config)
{
    ClawtConfig *fleet = clawt_agent_config_get_config(config);
    g_autofree gchar *workspace = clawt_agent_config_get_workspace(config);
    g_autoptr(GArray) line = NULL;
    WalledPaths *walled;
    guint i;

    if (fleet == NULL || workspace == NULL)
        return FALSE;

    walled = walled_paths_get(fleet);

    for (i = 0; i < walled->paths->len; i++) {
        const WalledPath *one = &g_array_index(walled->paths, WalledPath, i);

        if (one->agent == config)
            continue;
        if (line == NULL)
            line = lineage(workspace);
        if (is_in_line(line, one->path))
            return TRUE;
    }

    return FALSE;
}

gboolean
clawt_agent_config_follows_links(ClawtAgentConfig *config)
{
    g_return_val_if_fail(config != NULL, FALSE);

    return has_no_wall(config) && !is_shared_with_a_walled_one(config);
}

/*
 * The answer per CLI, kept: it is a class datum and cannot change while
 * the process runs, and every agent listing asks it for every agent.
 * The value is the refusal, or "" for a CLI that can be confined.
 */
G_LOCK_DEFINE_STATIC(confine_tools_answers);
static GHashTable *confine_tools_answers;

gchar *
clawt_confine_tools_provider_refusal(const gchar *provider)
{
    const gchar *cli = lc_provider_type_normalize(provider, "agent");
    const gchar *known;
    gchar *answer;

    /* A provider libreclaw does not run is refused elsewhere, by name. */
    if (cli == NULL)
        return g_strdup_printf("provider '%s' is not one libreclaw runs",
                               provider != NULL ? provider : "(none)");

    G_LOCK(confine_tools_answers);
    if (confine_tools_answers == NULL)
        confine_tools_answers = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                      g_free, g_free);
    known = g_hash_table_lookup(confine_tools_answers, cli);
    if (known != NULL) {
        answer = (*known != '\0') ? g_strdup(known) : NULL;
        G_UNLOCK(confine_tools_answers);
        return answer;
    }
    G_UNLOCK(confine_tools_answers);

    /*
     * A probe client, built and dropped: what it can do is a class datum,
     * and building one starts nothing.  The same route the account check
     * takes for config_dir support.
     */
    {
        g_autoptr(AiCliClient) probe =
            lc_client_factory_new(cli, NULL, NULL, NULL, FALSE);

        if (probe == NULL)
            answer = g_strdup_printf("libreclaw could not build a %s client",
                                     cli);
        else if (ai_cli_client_can_confine_tools(probe))
            answer = NULL;
        else
            answer = g_strdup_printf(
                "%s cannot have its own tools taken away: %s", cli,
                ai_cli_client_get_confine_tools_refusal(probe));
    }

    G_LOCK(confine_tools_answers);
    g_hash_table_replace(confine_tools_answers, g_strdup(cli),
                         g_strdup(answer != NULL ? answer : ""));
    G_UNLOCK(confine_tools_answers);

    return answer;
}

const gchar *
clawt_confine_tools_computer_refusal(ClawtComputerType type)
{
    /*
     * No default: below, so -Wswitch names the next computer type and
     * somebody decides whether it can hold a confined agent.  The
     * permissive answer here is the dangerous one.
     */
    switch (type) {
    case CLAWT_COMPUTER_CONTAINER:
    case CLAWT_COMPUTER_VM:
        return NULL;

    case CLAWT_COMPUTER_SSH:
        /*
         * Its workspace, its task checkouts and its conversation
         * directories are on this machine, and nothing mounts them over
         * there: a confined agent could reach none of its own work.
         */
        return "an ssh computer cannot see the agent's workspace, task "
               "checkouts or conversation directories, which stay on this "
               "machine; use a container or a VM";

    case CLAWT_COMPUTER_HOST:
    case CLAWT_COMPUTER_DISPLAY:
        /*
         * The tools run on the host, inside computer.host.confine -- so
         * the agent is confined to what that mode lets clawtilla's own
         * tools reach, which is narrower than what its CLI's tools
         * reached.  Allowed; docs/computers.org says what it buys.
         */
        return NULL;

    case CLAWT_COMPUTER_DISTROBOX:
        return "a distrobox shares the home directory with the host, so "
               "confining the agent's tools to it would confine nothing; "
               "use a container or a VM";

    case CLAWT_COMPUTER_NONE:
        return "the agent has no computer, so with its own tools taken "
               "away it would have no shell and no files at all; give it "
               "a container or a VM";
    }

    return "this computer type has not been checked for confined tools";
}

/* Whether the agent can write in directory @dir. */
typedef gboolean (*WritesIn)(const gchar *dir, gpointer data);

/*
 * Whether @path goes through a link that is somewhere the agent can
 * write, so that where it leads is the agent's choice and not that of
 * whoever named the path.  Followed one component at a time, since the
 * link can be in the middle, or behind another link.  With %FALSE, @end
 * is where it leads, whether or not there is anything.
 */
static gboolean
goes_through_a_link(const gchar *path, WritesIn writes, gpointer data,
                    gchar **end)
{
    g_autoptr(GPtrArray) rest = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *here = g_strdup("/");
    g_auto(GStrv) parts = NULL;
    guint links = 0;
    gint i;

    if (path == NULL || !g_path_is_absolute(path))
        return FALSE;

    /* The next component is the last of @rest. */
    parts = g_strsplit(path, "/", -1);
    for (i = (gint)g_strv_length(parts) - 1; i >= 0; i--)
        g_ptr_array_add(rest, g_strdup(parts[i]));

    while (rest->len > 0) {
        g_autofree gchar *name = g_ptr_array_steal_index(rest,
                                                         rest->len - 1);
        g_autofree gchar *next = NULL;
        g_autofree gchar *target = NULL;

        if (*name == '\0' || g_strcmp0(name, ".") == 0)
            continue;

        next = (g_strcmp0(name, "..") == 0)
            ? g_path_get_dirname(here)
            : g_build_filename(here, name, NULL);
        target = (g_strcmp0(name, "..") == 0)
            ? NULL : g_file_read_link(next, NULL);

        if (target == NULL) {
            g_free(here);
            here = g_steal_pointer(&next);
            continue;
        }

        if (writes(here, data))
            return TRUE;

        /* The kernel's own limit; past it nothing opens the path. */
        if (++links > 40)
            return FALSE;

        g_strfreev(parts);
        parts = g_strsplit(target, "/", -1);
        for (i = (gint)g_strv_length(parts) - 1; i >= 0; i--)
            g_ptr_array_add(rest, g_strdup(parts[i]));

        if (g_path_is_absolute(target)) {
            g_free(here);
            here = g_strdup("/");
        }
    }

    if (end != NULL)
        *end = g_steal_pointer(&here);

    return FALSE;
}

/* ── A login directory within the agent's reach ──────────────────── */

/* What can keep an agent from writing in a part of a place it has. */
typedef enum {
    HOLD_NONE,    /* a VM, where the guest's root undoes a mount */
    HOLD_WORDS,   /* a host whose commands are only read for paths */
    HOLD_MOUNTS,  /* a container: a read-only mount over it */
    HOLD_BOX      /* bubblewrap: that, or a denied directory */
} Hold;

/* Somewhere the agent can write, and how the operator would say so. */
typedef struct {
    gchar *path;   /* as it is written */
    gchar *real;   /* its links followed */
    gchar *inside; /* where its computer has it; NULL: nothing covers it */
    gchar *what;
    gchar *cure;
} Place;

/* A directory mounted over a part of a place, or taken out of it. */
typedef struct {
    gchar    *inside;
    gboolean  writable;
    gboolean  denied;
} Cover;

/* Where one agent can write, and where in there it cannot. */
typedef struct {
    Hold       hold;
    gboolean   shares;  /* takes mounts, so one can be suggested */
    GPtrArray *places;
    GPtrArray *covers;
    GStrv      denied;  /* computer.host.deny_paths, on a host computer */
} Reach;

/* A path a host CLI reads, and what decides what is there. */
typedef struct {
    gchar     *path;
    gchar     *real;
    GPtrArray *turns;  /* each directory with a link on the way to it */
} Trail;

static void
place_free(gpointer data)
{
    Place *place = data;

    g_free(place->path);
    g_free(place->real);
    g_free(place->inside);
    g_free(place->what);
    g_free(place->cure);
    g_free(place);
}

static void
cover_free(gpointer data)
{
    Cover *cover = data;

    g_free(cover->inside);
    g_free(cover);
}

static void
reach_free(Reach *reach)
{
    g_ptr_array_unref(reach->places);
    g_ptr_array_unref(reach->covers);
    g_strfreev(reach->denied);
    g_free(reach);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Reach, reach_free)

static void
trail_free(gpointer data)
{
    Trail *trail = data;

    g_free(trail->path);
    g_free(trail->real);
    g_ptr_array_unref(trail->turns);
    g_free(trail);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Trail, trail_free)

static gboolean
note_turn(const gchar *dir, gpointer data)
{
    g_ptr_array_add(data, g_strdup(dir));

    return FALSE;
}

static Trail *
trail_new(const gchar *path)
{
    Trail *trail = g_new0(Trail, 1);

    trail->path = g_strdup(path);
    trail->turns = g_ptr_array_new_with_free_func(g_free);
    goes_through_a_link(path, note_turn, trail->turns, &trail->real);
    if (trail->real == NULL)
        trail->real = clawt_canonicalize_missing(path);

    return trail;
}

/*
 * @inside is where the agent's computer has the place; NULL for the same
 * path as here, "" for a place nothing can cover a part of.
 */
static void
add_place(Reach *reach, const gchar *path, const gchar *inside,
          const gchar *what, const gchar *cure)
{
    Place *place;

    if (path == NULL || *path == '\0')
        return;

    place = g_new0(Place, 1);
    place->path = clawt_expand_path(path);
    place->real = clawt_canonicalize_missing(path);
    if (inside == NULL)
        place->inside = g_strdup(place->real);
    else if (*inside != '\0')
        place->inside = g_canonicalize_filename(inside, "/");
    place->what = g_strdup(what);
    place->cure = g_strdup(cure);
    g_ptr_array_add(reach->places, place);
}

/*
 * A directory only.  A file bound over another comes loose when somebody
 * on this host replaces that one by renaming over it, which is how every
 * editor and CLI saves its settings.
 */
static void
add_cover(Reach *reach, const gchar *source, const gchar *inside,
          gboolean writable, gboolean denied)
{
    g_autofree gchar *real = NULL;
    Cover *cover;

    if (source == NULL || *source == '\0')
        return;

    real = clawt_canonicalize_missing(source);
    if (!g_file_test(real, G_FILE_TEST_IS_DIR))
        return;

    cover = g_new0(Cover, 1);
    cover->inside = inside != NULL ? g_canonicalize_filename(inside, "/")
                                   : g_strdup(real);
    cover->writable = writable;
    cover->denied = denied;
    g_ptr_array_add(reach->covers, cover);
}

/* The one that shows at @inside: a denial, else a read-only mount. */
static const Cover *
cover_at(Reach *reach, const gchar *inside)
{
    const Cover *found = NULL;
    guint i;

    for (i = 0; i < reach->covers->len; i++) {
        const Cover *cover = g_ptr_array_index(reach->covers, i);

        if (g_strcmp0(cover->inside, inside) != 0)
            continue;
        if (cover->denied)
            return cover;
        if (found == NULL || !cover->writable)
            found = cover;
    }

    return found;
}

/*
 * Whether the agent's computer keeps it from writing at @spot, which is
 * in @place.  Every directory on the way down that it can write in has to
 * be a mount: a plain one is renamed with the read-only mount inside it,
 * and another made at the old name.  With @loose that is not asked, which
 * tells a cover in the wrong place from none.
 */
static gboolean
is_held(Reach *reach, Place *place, const gchar *spot, gboolean loose)
{
    g_autofree gchar *at = g_strdup(place->inside);
    g_auto(GStrv) parts = NULL;
    gboolean held = FALSE;
    guint i;

    if ((reach->hold != HOLD_MOUNTS && reach->hold != HOLD_BOX) ||
        at == NULL || !clawt_path_is_within(spot, place->real))
        return FALSE;

    parts = g_strsplit(spot + strlen(place->real), "/", -1);
    for (i = 0; parts[i] != NULL; i++) {
        const Cover *cover;
        gchar *next;

        if (*parts[i] == '\0')
            continue;

        next = g_build_filename(at, parts[i], NULL);
        g_free(at);
        at = next;

        cover = cover_at(reach, at);
        if (cover == NULL) {
            if (!held && !loose)
                return FALSE;
            continue;
        }
        if (cover->denied)
            return TRUE;
        held = !cover->writable;
    }

    return held;
}

/* Whether @mount brings a directory of this host to the agent. */
static gboolean
is_a_folder(ClawtAgentConfig *config, ClawtMount *mount, gboolean shared,
            GPtrArray *own)
{
    ClawtMountType kind = clawt_mount_get_mount_type(mount);
    guint i;

    if (kind == CLAWT_MOUNT_VOLUME || kind == CLAWT_MOUNT_TMPFS)
        return FALSE;
    if (!shared)
        return TRUE;

    /* Its own at the same path is what it has instead. */
    for (i = 0; own != NULL && i < own->len; i++) {
        if (g_strcmp0(clawt_mount_get_target(g_ptr_array_index(own, i)),
                      clawt_mount_get_target(mount)) == 0)
            return FALSE;
    }

    return clawt_mount_covers(mount, clawt_agent_config_get_id(config),
                              clawt_agent_config_get_string(config, "team"));
}

/*
 * The shared folders among @mounts: as places, those the agent can write
 * in, and else as covers, those it cannot and those that are a mount of
 * their own.  With @shared they are `defaults.mounts`.  On a host computer
 * a folder is a path its commands may name, and only bubblewrap holds it
 * read-only.
 */
static void
add_mounts(Reach *reach, ClawtAgentConfig *config, GPtrArray *mounts,
           gboolean shared, GPtrArray *own, gboolean as_places)
{
    ClawtConfig *fleet = clawt_agent_config_get_config(config);
    ClawtComputerType type = (ClawtComputerType)clawt_agent_config_get_enum(
        config, "computer.type");
    gboolean words = reach->hold == HOLD_WORDS;
    guint i;

    if (shared && (!clawt_computer_type_takes_mounts(type) ||
                   !clawt_agent_config_get_boolean(config,
                                                   "computer.default_mounts")))
        return;

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        const gchar *source = clawt_mount_get_source(mount);
        const gchar *inside = reach->shares ? clawt_mount_get_target(mount)
                                            : NULL;
        gboolean writable = clawt_mount_get_mode(mount) ==
                            CLAWT_MOUNT_MODE_RW;

        if (!is_a_folder(config, mount, shared, own))
            continue;

        if (!as_places) {
            add_cover(reach, source, inside, writable, FALSE);
            continue;
        }
        if (!writable && !words)
            continue;

        /* A home directory is refused read-only too, for its sockets. */
        add_place(reach, source, inside,
                  shared ? "a folder in defaults.mounts"
                         : "a folder in computer.mounts",
                  words || clawt_mount_exposes_sockets(source, fleet, NULL)
                      ? "share a directory that does not hold it"
                      : "share a directory that does not hold it, or share "
                        "it with mode ro");
    }
}

/*
 * The workspaces in @config's computer: its own, and on a shared computer
 * those of everybody else on it.
 */
static void
add_workspaces(Reach *reach, ClawtAgentConfig *config)
{
    ClawtConfig *fleet = clawt_agent_config_get_config(config);
    const gchar *machine = clawt_agent_config_get_string(config,
                                                         "computer.use");
    g_autofree gchar *workspace = clawt_agent_config_get_workspace(config);
    GPtrArray *agents = fleet != NULL ? clawt_config_get_agents(fleet) : NULL;
    g_autofree gchar *mine = NULL;
    guint i;

    if (machine != NULL && *machine == '\0')
        machine = NULL;
    if (reach->shares)
        mine = machine != NULL
            ? clawt_computer_shared_workspace_path(
                  clawt_agent_config_get_id(config))
            : g_strdup(CLAWT_WORKSPACE_MOUNT_POINT);

    add_place(reach, workspace, mine, "its workspace",
              "give the agent a workspace that does not hold it");

    for (i = 0; machine != NULL && agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *other = g_ptr_array_index(agents, i);
        const gchar *id = clawt_agent_config_get_id(other);
        g_autofree gchar *theirs = NULL;
        g_autofree gchar *inside = NULL;
        g_autofree gchar *what = NULL;

        if (other == config ||
            g_strcmp0(clawt_agent_config_get_string(other, "computer.use"),
                      machine) != 0)
            continue;

        theirs = clawt_agent_config_get_workspace(other);
        inside = clawt_computer_shared_workspace_path(id);
        what = g_strdup_printf("the workspace of %s, on the same computer",
                               id);
        add_place(reach, theirs, inside, what,
                  "give that agent a workspace that does not hold it");
    }
}

static Reach *
reach_new(ClawtAgentConfig *config)
{
    Reach *reach = g_new0(Reach, 1);

    reach->places = g_ptr_array_new_with_free_func(place_free);
    reach->covers = g_ptr_array_new_with_free_func(cover_free);

    switch ((ClawtComputerType)clawt_agent_config_get_enum(
                config, "computer.type")) {
    case CLAWT_COMPUTER_HOST:
    case CLAWT_COMPUTER_DISPLAY:
        reach->hold = clawt_agent_config_get_enum(config,
                                                  "computer.host.confine") ==
                      CLAWT_CONFINE_BWRAP ? HOLD_BOX : HOLD_WORDS;
        break;
    case CLAWT_COMPUTER_CONTAINER:
        reach->hold = HOLD_MOUNTS;
        reach->shares = TRUE;
        break;
    case CLAWT_COMPUTER_VM:
        reach->shares = TRUE;
        break;
    case CLAWT_COMPUTER_NONE:
    case CLAWT_COMPUTER_SSH:
    case CLAWT_COMPUTER_DISTROBOX:
        /* Refused with confined tools before this is asked. */
        break;
    }

    return reach;
}

/*
 * Every place on this host that the agent can write in; with @added,
 * only that folder, judged with what the agent has already.
 */
static Reach *
reach_of(ClawtAgentConfig *config, ClawtMount *added, gboolean shared)
{
    Reach *reach = reach_new(config);
    ClawtConfig *fleet = clawt_agent_config_get_config(config);
    g_autoptr(GPtrArray) own = NULL;
    g_autoptr(GPtrArray) defaults = NULL;
    g_autoptr(GPtrArray) one = NULL;
    gboolean host = reach->hold == HOLD_BOX || reach->hold == HOLD_WORDS;
    guint i;

    clawt_config_mount_warnings_push();
    own = clawt_agent_config_get_mounts(config);
    if (fleet != NULL)
        defaults = clawt_config_get_default_mounts(fleet);
    clawt_config_mount_warnings_pop();

    add_mounts(reach, config, own, FALSE, NULL, FALSE);
    add_mounts(reach, config, defaults, TRUE, own, FALSE);

    if (host) {
        g_auto(GStrv) allow = clawt_agent_config_get_string_list(
            config, "computer.host.allow_paths");
        const gchar *root = clawt_agent_config_get_string(
            config, "computer.host.root");

        reach->denied = clawt_agent_config_get_string_list(
            config, "computer.host.deny_paths");

        add_cover(reach, root, NULL, TRUE, FALSE);
        for (i = 0; allow != NULL && allow[i] != NULL; i++)
            add_cover(reach, allow[i], NULL, TRUE, FALSE);
        for (i = 0; reach->denied != NULL && reach->denied[i] != NULL; i++)
            add_cover(reach, reach->denied[i], NULL, FALSE, TRUE);

        if (added == NULL) {
            add_place(reach, root, NULL, "computer.host.root",
                      "set computer.host.root to a directory that does not "
                      "hold it");
            for (i = 0; allow != NULL && allow[i] != NULL; i++)
                add_place(reach, allow[i], NULL, "computer.host.allow_paths",
                          "take it out of computer.host.allow_paths");
        }
    }

    if (added != NULL) {
        one = g_ptr_array_new();
        g_ptr_array_add(one, added);
        add_mounts(reach, config, one, shared, own, TRUE);

        return reach;
    }

    add_workspaces(reach, config);
    add_mounts(reach, config, own, FALSE, NULL, TRUE);
    add_mounts(reach, config, defaults, TRUE, own, TRUE);

    if (fleet != NULL &&
        clawt_agent_config_get_boolean(config, "computer.exchange")) {
        g_autofree gchar *exchange =
            clawt_config_get_path_value(fleet, "defaults.exchange_dir");

        add_place(reach, exchange, "", "defaults.exchange_dir",
                  "set defaults.exchange_dir to a directory that does not "
                  "hold it");
    }

    return reach;
}

/*
 * What an agent that writes in @place decides about @trail: %NULL for
 * nothing, or the directory or file it does it by.  It is in there, or
 * @place is a part of it, or a link on the way to it is in there.
 */
static const gchar *
place_reaches(Reach *reach, Place *place, const Trail *trail)
{
    guint i;

    if (clawt_path_is_within(place->real, trail->real) ||
        (clawt_path_is_within(trail->real, place->real) &&
         !is_held(reach, place, trail->real, FALSE)))
        return trail->real;

    for (i = 0; i < trail->turns->len; i++) {
        const gchar *dir = g_ptr_array_index(trail->turns, i);

        if (clawt_path_is_within(dir, place->real) &&
            !is_held(reach, place, dir, FALSE))
            return dir;
    }

    return NULL;
}

/* The part of @spot directly below @place, or %NULL when it is @place. */
static gchar *
first_below(Place *place, const gchar *spot)
{
    g_auto(GStrv) parts = NULL;
    guint i;

    if (!clawt_path_is_within(spot, place->real))
        return NULL;

    parts = g_strsplit(spot + strlen(place->real), "/", -1);
    for (i = 0; parts[i] != NULL; i++) {
        if (*parts[i] != '\0')
            return g_strdup(parts[i]);
    }

    return NULL;
}

/*
 * How the operator keeps @spot from the agent and @place with it, as the
 * end of a sentence; %NULL when only @place can be changed.
 */
static gchar *
how_to_hold(Reach *reach, ClawtConfig *fleet, Place *place,
            const gchar *spot)
{
    g_autofree gchar *name = first_below(place, spot);
    g_autofree gchar *dir = NULL;
    g_autofree gchar *inside = NULL;
    g_autofree gchar *why = NULL;

    if (reach->hold == HOLD_NONE || place->inside == NULL || name == NULL)
        return NULL;

    dir = g_build_filename(place->real, name, NULL);
    inside = g_build_filename(place->inside, name, NULL);
    if (!g_file_test(dir, G_FILE_TEST_IS_DIR))
        return g_strdup_printf("put %s in a directory of its own, which can "
                               "be shared with mode ro", dir);
    if (clawt_mount_exposes_sockets(dir, fleet, NULL))
        return NULL;

    /* One that is there already, and why it is not enough. */
    if (is_held(reach, place, spot, TRUE))
        why = g_strdup_printf(" (what covers it now is further down, and %s "
                              "can be renamed with that in it)", dir);

    if (reach->hold == HOLD_MOUNTS)
        return g_strdup_printf("add a mount over it with source %s, target "
                               "%s and mode ro%s", dir, inside,
                               why != NULL ? why : "");

    return g_strdup_printf("%sadd a mount with source %s and mode ro, or "
                           "name that directory in computer.host.deny_paths%s",
                           reach->hold == HOLD_WORDS
                               ? "set computer.host.confine to bwrap, "
                                 "without which neither a read-only mount "
                                 "nor deny_paths stops a write, and "
                               : "",
                           dir, why != NULL ? why : "");
}

/* Why `deny_paths` naming @spot did not settle it, or "". */
static gchar *
why_not_denied(Reach *reach, Place *place, const gchar *spot)
{
    guint i;

    for (i = 0; reach->denied != NULL && reach->denied[i] != NULL; i++) {
        g_autofree gchar *real = clawt_canonicalize_missing(
            reach->denied[i]);

        if (!clawt_path_is_within(spot, real) ||
            !clawt_path_is_within(real, place->real))
            continue;

        if (reach->hold == HOLD_WORDS)
            return g_strdup_printf(" (computer.host.deny_paths names %s, "
                                   "which holds only with "
                                   "computer.host.confine: bwrap)",
                                   reach->denied[i]);

        return g_strdup_printf(" (computer.host.deny_paths names %s, which "
                               "holds for a directory that exists and is "
                               "directly in %s, not for a file or anything "
                               "further down)", reach->denied[i],
                               place->path);
    }

    return g_strdup("");
}

/* The refusal when the agent decides @trail, a login, which is @what. */
static gchar *
path_refusal(Reach *reach, const Trail *trail, const gchar *what)
{
    guint i;

    for (i = 0; i < reach->places->len; i++) {
        Place *place = g_ptr_array_index(reach->places, i);
        const gchar *spot = place_reaches(reach, place, trail);
        g_autofree gchar *denied = NULL;

        if (spot == NULL)
            continue;

        denied = why_not_denied(reach, place, spot);

        return g_strdup_printf(
            "computer.confine_tools: the agent can write in %s (%s), and so "
            "in %s, %s, which decides what runs on this host%s; %s, or turn "
            "computer.confine_tools off", place->path, place->what,
            trail->path, what, denied, place->cure);
    }

    return NULL;
}

/* The same of a link in @login, which leads somewhere it can write. */
static gchar *
link_refusal(Reach *reach, ClawtConfig *fleet, const Trail *trail,
             const gchar *login)
{
    g_autofree gchar *skills = g_strconcat(login, "/skills/", NULL);
    const gchar *copy = "";
    guint i;

    /* What a copy settles; the target of a linked skill is a checkout. */
    if (g_str_has_suffix(trail->real, "/data/skills/clawtilla"))
        copy = "run `make install-skill SKILLS_COPY=1`, which copies the "
               "skill instead of linking it, or ";
    else if (g_str_has_prefix(trail->path, skills))
        copy = "copy the skill there instead of linking it, or ";

    for (i = 0; i < reach->places->len; i++) {
        Place *place = g_ptr_array_index(reach->places, i);
        const gchar *spot = place_reaches(reach, place, trail);
        g_autofree gchar *hold = NULL;
        g_autofree gchar *denied = NULL;

        if (spot == NULL)
            continue;

        denied = why_not_denied(reach, place, spot);
        hold = how_to_hold(reach, fleet, place, spot);

        return g_strdup_printf(
            "computer.confine_tools: %s is a link to %s, which the agent can "
            "change through %s (%s), and a CLI on this host runs what it "
            "finds there%s; %s%s%s%s, or turn computer.confine_tools off",
            trail->path, trail->real, place->path, place->what, denied, copy,
            hold != NULL ? hold : "", hold != NULL ? ", or " : "",
            place->cure);
    }

    return NULL;
}

/* ── Where the links in a login directory lead ───────────────────── */

/*
 * How much of one login directory is read for links.  Past it the agent
 * is refused: what was not read is not known to be safe.
 */
#define LOGIN_ENTRIES_MAX (20000)

/* Directories below the login that are read, and how far down. */
#define LOGIN_LEVELS (2)

typedef struct {
    GPtrArray *trails;
    guint      entries;
    gboolean   full;
} LoginLinks;

static void
login_links_free(gpointer data)
{
    LoginLinks *links = data;

    g_ptr_array_unref(links->trails);
    g_free(links);
}

/*
 * One listing asks the same of every agent, and the answer is a few
 * hundred reads: kept between clawt_agent_confine_listing_begin() and
 * _end() on this thread, and never for longer.
 */
typedef struct {
    guint       depth;
    GHashTable *seen;  /* login -> LoginLinks */
} Listing;

static void
listing_free(gpointer data)
{
    Listing *listing = data;

    g_clear_pointer(&listing->seen, g_hash_table_unref);
    g_free(listing);
}

static GPrivate listing_key = G_PRIVATE_INIT(listing_free);

void
clawt_agent_confine_listing_begin(void)
{
    Listing *listing = g_private_get(&listing_key);

    if (listing == NULL) {
        listing = g_new0(Listing, 1);
        g_private_set(&listing_key, listing);
    }

    if (listing->depth++ == 0)
        listing->seen = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, login_links_free);
}

void
clawt_agent_confine_listing_end(void)
{
    Listing *listing = g_private_get(&listing_key);

    g_return_if_fail(listing != NULL && listing->depth > 0);

    if (--listing->depth == 0)
        g_clear_pointer(&listing->seen, g_hash_table_unref);
}

/*
 * Everything in @dir that is a link is noted; with @levels left, the
 * directories in it are read too, a linked one through its link.  What
 * cannot be opened is not read by a CLI of this user either.
 */
static void
read_links(LoginLinks *links, const gchar *dir, guint levels,
           gboolean deeper)
{
    DIR *listing = opendir(dir);
    struct dirent *entry;

    while (listing != NULL && !links->full &&
           (entry = readdir(listing)) != NULL) {
        g_autofree gchar *path = NULL;
        struct stat info;
        gboolean is_link;
        gboolean is_dir;

        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0)
            continue;

        if (++links->entries > LOGIN_ENTRIES_MAX) {
            links->full = TRUE;
            break;
        }

        path = g_build_filename(dir, entry->d_name, NULL);
        is_link = entry->d_type == DT_LNK;
        is_dir = entry->d_type == DT_DIR;
        if (entry->d_type == DT_UNKNOWN && lstat(path, &info) == 0) {
            is_link = S_ISLNK(info.st_mode);
            is_dir = S_ISDIR(info.st_mode);
        }

        if (is_link)
            g_ptr_array_add(links->trails, trail_new(path));
        if (deeper && levels > 1 &&
            (is_dir || (is_link && stat(path, &info) == 0 &&
                        S_ISDIR(info.st_mode))))
            read_links(links, path, levels - 1, TRUE);
    }

    if (listing != NULL)
        closedir(listing);
}

/*
 * The links in @login, where @cli keeps what it runs on: each one at the
 * top, whatever its name, and LOGIN_LEVELS down in the directories a CLI
 * loads something from.  Those are what a box is given of a login
 * (clawt_login_nth_loaded_dir()) and the names below, which a CLI may
 * start to read before clawtilla passes them on.
 */
static LoginLinks *
login_links_new(const gchar *cli, const gchar *login)
{
    static const gchar *const also[] = {
        "agents", "commands", "extensions", "hooks", "plugins", "policies",
        "prompts", "rules", "skills", "tools"
    };
    LoginLinks *links = g_new0(LoginLinks, 1);
    g_autoptr(GHashTable) done = g_hash_table_new(g_str_hash, g_str_equal);
    const gchar *name;
    guint i;

    links->trails = g_ptr_array_new_with_free_func(trail_free);
    read_links(links, login, 1, FALSE);

    for (i = 0; (name = clawt_login_nth_loaded_dir(cli, login, i)) != NULL;
         i++)
        g_hash_table_add(done, (gpointer)name);
    for (i = 0; i < G_N_ELEMENTS(also); i++)
        g_hash_table_add(done, (gpointer)also[i]);

    {
        GHashTableIter iter;
        gpointer key;

        g_hash_table_iter_init(&iter, done);
        while (g_hash_table_iter_next(&iter, &key, NULL)) {
            g_autofree gchar *dir = g_build_filename(login, key, NULL);

            read_links(links, dir, LOGIN_LEVELS, TRUE);
        }
    }

    return links;
}

/*
 * The refusal when the agent decides what is in @login, which is @what:
 * the directory itself, or where a link in it leads.
 */
static gchar *
directory_refusal(Reach *reach, ClawtConfig *fleet, const gchar *cli,
                  const gchar *login, const gchar *what)
{
    Listing *listing = g_private_get(&listing_key);
    gboolean keep = listing != NULL && listing->depth > 0;
    g_autoptr(Trail) trail = trail_new(login);
    g_autofree gchar *key = g_strconcat(cli != NULL ? cli : "", ":", login,
                                        NULL);
    LoginLinks *links = NULL;
    gchar *why;
    guint i;

    why = path_refusal(reach, trail, what);
    if (why != NULL)
        return why;

    if (keep)
        links = g_hash_table_lookup(listing->seen, key);
    if (links == NULL) {
        links = login_links_new(cli, login);
        if (keep)
            g_hash_table_insert(listing->seen, g_steal_pointer(&key), links);
    }

    for (i = 0; why == NULL && i < links->trails->len; i++)
        why = link_refusal(reach, fleet, g_ptr_array_index(links->trails, i),
                           login);

    if (why == NULL && links->full)
        why = g_strdup_printf(
            "computer.confine_tools: %s, %s, has more than %d entries, too "
            "many to tell whether a link in it leads somewhere the agent can "
            "write; make it smaller, or turn computer.confine_tools off",
            login, what, LOGIN_ENTRIES_MAX);

    if (!keep)
        login_links_free(links);

    return why;
}

/* An environment is handed over as it is written: no shell reads it. */
static gchar *
not_a_whole_path(const gchar *name, const gchar *value)
{
    return g_strdup_printf("computer.confine_tools: %s in env: is '%s', and "
                           "nothing expands the ~ there, so the CLI would "
                           "look for its login in a directory of that name "
                           "in the agent's workspace; write the whole path",
                           name, value);
}

/*
 * The directories that @cli reads as its login because of @env, the
 * agent's own environment, or of the daemon's.  The variables are
 * ai-glib's, `NAME` or `NAME=part`; a relative value is looked for from
 * the workspace, which is where the CLI runs.
 */
static gchar *
login_by_environment(Reach *reach, ClawtConfig *fleet, GHashTable *env,
                     const gchar *cli, const gchar *workspace,
                     const gchar *what)
{
    g_autoptr(AiCliClient) probe =
        lc_client_factory_new(cli, NULL, NULL, NULL, FALSE);
    const gchar *const *names = probe != NULL
        ? AI_CLI_CLIENT_GET_CLASS(probe)->config_dir_env : NULL;
    const gchar *home = g_hash_table_lookup(env, "HOME");
    gchar *why = NULL;
    guint i;

    for (i = 0; why == NULL && names != NULL && names[i] != NULL; i++) {
        g_auto(GStrv) pair = g_strsplit(names[i], "=", 2);
        const gchar *value = g_hash_table_lookup(env, pair[0]);
        g_autofree gchar *dir = NULL;

        if (value == NULL)
            value = g_getenv(pair[0]);
        if (value == NULL || *value == '\0')
            continue;
        if (*value == '~')
            return not_a_whole_path(pair[0], value);

        dir = g_canonicalize_filename(value, workspace);
        /* A base directory, in which the CLI has one of its own name. */
        if (pair[1] != NULL) {
            gchar *own = g_build_filename(dir, cli, NULL);

            g_free(dir);
            dir = own;
        }
        why = directory_refusal(reach, fleet, cli, dir, what);
    }

    /* And the directories in a home directory of the agent's own. */
    if (why == NULL && home != NULL && *home != '\0') {
        g_auto(GStrv) usual = clawt_agent_confine_default_login_paths(cli);

        if (*home == '~')
            return not_a_whole_path("HOME", home);

        for (i = 0; why == NULL && usual[i] != NULL; i++) {
            g_autofree gchar *dir = NULL;

            if (!clawt_path_is_within(usual[i], g_get_home_dir()))
                continue;

            dir = g_build_filename(home,
                                   usual[i] + strlen(g_get_home_dir()),
                                   NULL);
            if (!g_path_is_absolute(dir)) {
                gchar *whole = g_canonicalize_filename(dir, workspace);

                g_free(dir);
                dir = whole;
            }
            why = directory_refusal(reach, fleet, cli, dir, what);
        }
    }

    return why;
}

/* Whether the agent runs on @cli, or falls back to it. */
static gboolean
agent_runs_on(ClawtAgentConfig *config, GPtrArray *fallbacks,
              const gchar *cli)
{
    guint i;

    if (g_strcmp0(lc_provider_type_normalize(
                      clawt_agent_config_get_string(config, "model.provider"),
                      "agent"), cli) == 0)
        return TRUE;

    for (i = 0; i < fallbacks->len; i++) {
        const ClawtModelFallback *entry = g_ptr_array_index(fallbacks, i);

        if (g_strcmp0(lc_provider_type_normalize(entry->provider, "agent"),
                      cli) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Why @config cannot be confined because of @reach: a CLI's hooks,
 * settings and MCP servers come out of its login directory and run on
 * this host, so an agent that can write there is behind no wall.
 *
 * Every CLI's directory and every account, not only this agent's: another
 * agent, or the operator, runs on the others.  A CLI's usual directory
 * that is not there, and that this agent does not use, is nobody's.
 */
static gchar *
login_refusal(ClawtAgentConfig *config, Reach *reach)
{
    ClawtConfig *fleet = clawt_agent_config_get_config(config);
    g_autofree gchar *workspace = clawt_agent_config_get_workspace(config);
    g_autoptr(GPtrArray) fallbacks = clawt_agent_config_get_fallbacks(config);
    g_autoptr(GHashTable) env = clawt_agent_config_get_env(config);
    const ClawtProviderInfo *providers;
    gsize n_providers = 0;
    gsize i;

    if (reach->places->len == 0)
        return NULL;

    providers = clawt_model_catalog_get(&n_providers);
    for (i = 0; i < n_providers; i++) {
        const gchar *cli;
        g_auto(GStrv) usual = NULL;
        g_autofree gchar *what = NULL;
        gboolean ours;
        guint p;

        if (!providers[i].agent)
            continue;

        cli = lc_provider_type_normalize(providers[i].id, "agent");
        if (cli == NULL)
            continue;

        ours = agent_runs_on(config, fallbacks, cli);
        what = g_strdup_printf("where %s keeps its login, settings and hooks",
                               cli);
        usual = clawt_agent_confine_default_login_paths(cli);

        for (p = 0; usual[p] != NULL; p++) {
            gchar *why;

            if (!ours && !g_file_test(usual[p], G_FILE_TEST_EXISTS))
                continue;

            why = directory_refusal(reach, fleet, cli, usual[p], what);
            if (why != NULL)
                return why;
        }

        if (ours) {
            gchar *why = login_by_environment(reach, fleet, env, cli,
                                              workspace, what);

            if (why != NULL)
                return why;
        }
    }

    /* Where several CLIs look for skills, beside their own directory. */
    {
        g_autofree gchar *shared = g_build_filename(g_get_home_dir(),
                                                    ".agents", NULL);

        if (g_file_test(shared, G_FILE_TEST_EXISTS)) {
            gchar *why = directory_refusal(reach, fleet, NULL, shared,
                                           "where CLIs share their skills");

            if (why != NULL)
                return why;
        }
    }

    if (fleet != NULL) {
        g_autoptr(GPtrArray) accounts = clawt_config_get_accounts(fleet);
        g_autofree gchar *state =
            clawt_config_get_path_value(fleet, "daemon.state_dir");
        guint a;

        for (a = 0; accounts != NULL && a < accounts->len; a++) {
            const ClawtAccountSpec *account = g_ptr_array_index(accounts, a);
            g_autofree gchar *what = NULL;
            gchar *why;

            /* A relative one is refused by clawt_account_check(). */
            if (account->config_dir == NULL ||
                !g_path_is_absolute(account->config_dir))
                continue;

            what = g_strdup_printf("the login directory of account '%s'",
                                   account->id);
            why = directory_refusal(
                reach, fleet,
                lc_provider_type_normalize(account->provider, "agent"),
                account->config_dir, what);
            if (why != NULL)
                return why;
        }

        /* What clawtilla itself writes for the CLI to start from. */
        if (state != NULL) {
            g_autofree gchar *launch = g_build_filename(state, "launch",
                                                        NULL);

            g_autoptr(Trail) trail = trail_new(launch);

            return path_refusal(reach, trail,
                                "where clawtilla keeps what the agent's CLI "
                                "is started from");
        }
    }

    return NULL;
}

gchar *
clawt_agent_confine_tools_refusal(ClawtAgentConfig *config)
{
    g_autoptr(GPtrArray) fallbacks = NULL;
    ClawtComputerType type;
    const gchar *computer;
    gchar *why;
    guint i;

    g_return_val_if_fail(config != NULL, NULL);

    type = (ClawtComputerType)clawt_agent_config_get_enum(config,
                                                          "computer.type");
    computer = clawt_confine_tools_computer_refusal(type);
    if (computer != NULL)
        return g_strdup_printf("computer.confine_tools: %s", computer);

    /*
     * A container or VM reaches the agent's checkouts and conversation
     * directories through the workspace mount (they live under the
     * workspace); without it the agent could work on nothing of its own.
     */
    if ((type == CLAWT_COMPUTER_CONTAINER || type == CLAWT_COMPUTER_VM) &&
        !clawt_agent_config_get_boolean(config, "computer.workspace"))
        return g_strdup("computer.confine_tools: needs computer.workspace "
                        "on -- the agent's task checkouts and conversation "
                        "directories are in its workspace, and without the "
                        "mount its computer cannot see them");

    why = clawt_confine_tools_provider_refusal(
        clawt_agent_config_get_string(config, "model.provider"));
    if (why != NULL) {
        g_autofree gchar *owned = why;

        return g_strdup_printf("computer.confine_tools: %s", owned);
    }

    /*
     * Every fallback too: libreclaw switches to one on its own when the
     * primary is out of quota, and a confined agent that failed over onto
     * a CLI with its tools would be unconfined from then on.  ai-glib
     * refuses that run anyway; saying so here makes it a refusal at
     * start rather than a turn that fails at 3 a.m.
     */
    fallbacks = clawt_agent_config_get_fallbacks(config);
    for (i = 0; i < fallbacks->len; i++) {
        const ClawtModelFallback *entry = g_ptr_array_index(fallbacks, i);

        why = clawt_confine_tools_provider_refusal(entry->provider);
        if (why != NULL) {
            g_autofree gchar *owned = why;

            return g_strdup_printf("computer.confine_tools: model.fallbacks "
                                   "entry %u (%s/%s): %s", i + 1,
                                   entry->provider,
                                   entry->model != NULL ? entry->model : "",
                                   owned);
        }
    }

    /*
     * And what its CLI is started from has to be out of its reach
     * (VENTURE #1030): the hooks in a login directory run on this host.
     */
    {
        g_autoptr(Reach) reach = reach_of(config, NULL, FALSE);

        return login_refusal(config, reach);
    }
}

gchar *
clawt_agent_confine_tools_mount_refusal(ClawtAgentConfig *config,
                                        ClawtMount       *mount,
                                        gboolean          shared)
{
    g_autoptr(Reach) reach = NULL;

    g_return_val_if_fail(config != NULL, NULL);
    g_return_val_if_fail(mount != NULL, NULL);

    if (!clawt_agent_confine_tools_wanted(config))
        return NULL;

    reach = reach_of(config, mount, shared);

    return login_refusal(config, reach);
}

gboolean
clawt_agent_confine_available(void)
{
    g_autofree gchar *bwrap = g_find_program_in_path("bwrap");

    return bwrap != NULL;
}

gboolean
clawt_agent_confine_check(ClawtAgentConfig *config, GError **error)
{
    g_return_val_if_fail(config != NULL, FALSE);

    if (!clawt_agent_confine_wanted(config))
        return TRUE;

    /*
     * An embedded agent is the daemon: there is no child process to wrap,
     * and running it anyway would be running it unconfined while its
     * configuration says otherwise.  Which key asked for it is named,
     * because an agent that inherited bwrap from defaults.confine has
     * nothing in its own block to explain the refusal.
     */
    if (clawt_agent_config_get_enum(config, "runtime.type") ==
            CLAWT_RUNTIME_EMBEDDED) {
        gboolean own = clawt_agent_config_has_key(config, "runtime.confine");

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "runtime.confine: bwrap%s cannot apply to "
                    "runtime.type: embedded -- an embedded agent runs "
                    "inside the daemon, so there is no process of its own "
                    "to put in a sandbox. Use runtime.type: process, or "
                    "set this agent's runtime.confine: none",
                    own ? "" : " (from defaults.confine)");
        return FALSE;
    }

    if (!clawt_agent_confine_available()) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                            "runtime.confine: bwrap needs bubblewrap, which "
                            "is not installed where the daemon runs; "
                            "install it (Fedora: bubblewrap) or set "
                            "runtime.confine: none. The agent is not run "
                            "unconfined instead");
        return FALSE;
    }

    return TRUE;
}

/* ── Where a CLI keeps its login ─────────────────────────────────── */

GStrv
clawt_agent_confine_default_login_paths(const gchar *provider)
{
    g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
    const gchar *home = g_get_home_dir();
    const gchar *cli;

    /*
     * Normalised the way libreclaw does, because that decides which CLI
     * runs: "claude" and "claude-code" are one login, and an unknown name
     * runs Claude Code.
     */
    cli = lc_provider_type_normalize(provider, "agent");

    if (g_strcmp0(cli, "claude-code") == 0 ||
        g_strcmp0(cli, "claude-tmux") == 0) {
        /*
         * Two places: the directory, and a JSON file beside it that holds
         * the account state and is rewritten on every token refresh.
         */
        g_ptr_array_add(out, g_build_filename(home, ".claude", NULL));
        g_ptr_array_add(out, g_build_filename(home, ".claude.json", NULL));
    } else if (g_strcmp0(cli, "codex-cli") == 0) {
        g_ptr_array_add(out, g_build_filename(home, ".codex", NULL));
    } else if (g_strcmp0(cli, "grok-build") == 0) {
        g_ptr_array_add(out, g_build_filename(home, ".grok", NULL));
    } else if (g_strcmp0(cli, "opencode") == 0) {
        g_ptr_array_add(out, g_build_filename(g_get_user_config_dir(),
                                              "opencode", NULL));
        g_ptr_array_add(out, g_build_filename(g_get_user_data_dir(),
                                              "opencode", NULL));
        g_ptr_array_add(out, g_build_filename(g_get_user_state_dir(),
                                              "opencode", NULL));
    } else if (g_strcmp0(cli, "cursor") == 0) {
        g_ptr_array_add(out, g_build_filename(home, ".cursor", NULL));
        g_ptr_array_add(out, g_build_filename(g_get_user_config_dir(),
                                              "cursor", NULL));
    } else if (g_strcmp0(cli, "antigravity") == 0) {
        g_ptr_array_add(out, g_build_filename(home, ".gemini", NULL));
    }

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

GStrv
clawt_agent_confine_login_paths(ClawtAgentConfig *config)
{
    ClawtConfig *fleet;
    const gchar *account_id;
    g_autoptr(ClawtAccountSpec) account = NULL;

    g_return_val_if_fail(config != NULL, NULL);

    fleet = clawt_agent_config_get_config(config);
    account_id = clawt_agent_config_get_string(config, "model.account");

    if (fleet != NULL && account_id != NULL && *account_id != '\0')
        account = clawt_config_get_account(fleet, account_id);

    if (account != NULL && account->config_dir != NULL &&
        g_strcmp0(lc_provider_type_normalize(
                      clawt_agent_config_get_string(config, "model.provider"),
                      "agent"), "opencode") == 0) {
        /*
         * opencode has no directory of its own to move: its account is
         * the three XDG base directories, and it keeps an `opencode` in
         * each.  Named one by one, so the agent's own copies are bound at
         * the same places as without an account.
         */
        static const gchar *const bases[] = { "config", "data", "state" };
        gchar **three = g_new0(gchar *, G_N_ELEMENTS(bases) + 1);
        guint b;

        for (b = 0; b < G_N_ELEMENTS(bases); b++)
            three[b] = g_build_filename(account->config_dir, bases[b],
                                        "opencode", NULL);
        return three;
    }

    if (account != NULL && account->config_dir != NULL) {
        gchar **one = g_new0(gchar *, 2);

        one[0] = g_strdup(account->config_dir);
        return one;
    }

    return clawt_agent_confine_default_login_paths(
        clawt_agent_config_get_string(config, "model.provider"));
}

/* ── Programs and what they need ─────────────────────────────────── */

/*
 * A path -- the operator's or the agent's own -- that would show
 * daemon.sock, the agent sockets or the link socket inside the box.  TRUE means the caller must not start
 * the box.  The mount is not dropped: a box that quietly lacks a mount
 * the config named is the same class of lie as one that quietly lacks
 * its confinement.
 */
static gboolean
refuse_socket_exposure(ClawtAgentConfig *config,
                       const gchar      *path,
                       GError          **error)
{
    ClawtConfig *fleet = clawt_agent_config_get_config(config);
    g_autoptr(GError) why = NULL;

    if (path == NULL || path[0] == '\0')
        return FALSE;

    if (!clawt_mount_exposes_sockets(path, fleet, &why))
        return FALSE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                "refusing to start the box: %s", why->message);
    return TRUE;
}

/*
 * The bind itself, with no question asked about what the path shows.
 *
 * Only two callers: grant(), once it has asked, and grant_daemon_path()
 * for the state directory and the socket files the daemon hands this
 * agent on purpose.  Nothing else may call it -- a bind that skips the socket
 * check is how a path written by the agent (.mcp.json, VENTURE #90)
 * put daemon.sock in its own box.
 *
 * Binds a path when it exists and the sandbox does not already reach it
 * *in the same mode*.  A program inside the workspace is not bound a
 * second time read-only over the writable bind -- which would make the
 * agent's own files unwritable for no reason anybody could see from the
 * configuration.
 *
 * But "already reachable" is not "already bound as asked" (VENTURE #753).
 * The exchange root is read-only with `shared/` and the agent's own
 * directory writable inside it; asked only whether they were reachable,
 * both were skipped, so every bwrap agent got them read-only while
 * clawt_computer_describe_mounts() said read-write.  And a read-only
 * mount under the workspace was skipped as covered, and stayed writable.
 * A bind whose mode differs from the grant that covers it is added, and
 * the sandbox writes binds out general to specific, so it stands.
 *
 * Only when the difference was asked for, though: @narrow.  A mount is
 * declared in a mode, and a read-only mount under the writable workspace
 * means the agent must not write there.  Every other read-only grant --
 * a program, its package, an .mcp.json target, a connector's directory
 * -- means "must be able to read", which a writable bind already
 * answers.  Treated as narrowing, an .mcp.json argument naming the
 * workspace put a read-only bind over the whole workspace and libreclaw
 * could not write its session store (VENTURE #859).
 */
static void
bind_path(ClawtSandbox *sandbox, const gchar *path, gboolean writable,
          gboolean narrow)
{
    g_autofree gchar *real = NULL;
    gboolean covered_writable = FALSE;

    if (path == NULL || *path == '\0' || !g_file_test(path, G_FILE_TEST_EXISTS))
        return;

    if (clawt_sandbox_path_grant(sandbox, path, &covered_writable) &&
        (covered_writable == writable || (covered_writable && !narrow)))
        return;

    /*
     * /usr and /etc are in every box already, read-only; binding a
     * program from there again says nothing and makes the argv harder to
     * read.  Asked of the resolved path, since /bin/sh is /usr/bin/bash.
     */
    real = clawt_canonicalize_missing(path);
    if (!writable && real != NULL &&
        (clawt_path_is_within(real, "/usr") ||
         clawt_path_is_within(real, "/etc")))
        return;

    clawt_sandbox_add_mount_path(sandbox, path, writable);
}

/*
 * Whether the agent can write in directory @dir: by a grant made so far,
 * or by a writable one of @mounts that is still to be made.
 */
static gboolean
agent_writes_in(ClawtSandbox *sandbox, GPtrArray *mounts, const gchar *dir)
{
    gboolean writable = FALSE;
    guint i;

    if (clawt_sandbox_path_grant(sandbox, dir, &writable) && writable)
        return TRUE;

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        const gchar *source = clawt_mount_get_source(mount);
        g_autofree gchar *real = NULL;

        if (clawt_mount_get_mode(mount) != CLAWT_MOUNT_MODE_RW ||
            source == NULL || !g_path_is_absolute(source))
            continue;

        real = clawt_canonicalize_missing(source);
        if (real != NULL && clawt_path_is_within(dir, real))
            return TRUE;
    }

    return FALSE;
}

/* The same, by what is or will be in the agent's box. */
typedef struct {
    ClawtSandbox *sandbox;
    GPtrArray    *mounts;
} BoxGrants;

static gboolean
box_writes_in(const gchar *dir, gpointer data)
{
    BoxGrants *box = data;

    return agent_writes_in(box->sandbox, box->mounts, dir);
}

static gboolean
agent_placed_link(ClawtSandbox *sandbox, GPtrArray *mounts,
                  const gchar *path)
{
    BoxGrants box = { sandbox, mounts };

    return goes_through_a_link(path, box_writes_in, &box, NULL);
}

/*
 * Whether the agent may choose @path: only what is in its box already, by
 * some grant of the operator's or the daemon's.  Judged canonically, so a
 * link in the workspace is where it points.
 *
 * It used to be bound because it was named (VENTURE #972): a server in
 * the agent's .mcp.json whose argument, command or #! line was the
 * operator's SSH key put the key in the box at the next start.
 */
static gboolean
agent_may_name(ClawtSandbox *sandbox, const gchar *path)
{
    g_autofree gchar *real = clawt_canonicalize_missing(path);

    if (real == NULL)
        return FALSE;

    return clawt_path_is_within(real, "/usr") ||
           clawt_path_is_within(real, "/etc") ||
           clawt_sandbox_path_grant(sandbox, real, NULL);
}

/*
 * A path somebody else named that the agent has pointed out of its box.
 * Says so and answers TRUE: the caller leaves it out.
 */
static gboolean
agent_redirected(ClawtSandbox *sandbox, ClawtAgentConfig *config,
                 GPtrArray *mounts, const gchar *path)
{
    g_autofree gchar *real = NULL;

    if (!agent_placed_link(sandbox, mounts, path) ||
        agent_may_name(sandbox, path))
        return FALSE;

    real = clawt_canonicalize_missing(path);
    g_warning("agent %s: %s leads to %s through a link in a place the agent "
              "can write, and was left out of its box",
              clawt_agent_config_get_id(config), path, real);

    return TRUE;
}

/*
 * The one choke point every bind of the box goes through (VENTURE #90).
 *
 * Asks clawt_mount_exposes_sockets() of @path first, before whether it
 * exists and before whether the sandbox already reaches it:
 *
 *  - before existence, because a path that is missing today is bound the
 *    day it appears -- an agent socket that a later start creates;
 *  - before the sandbox's own predicate, because that predicate answers
 *    for the canonical path, and a symlink in the workspace naming the
 *    socket directory is "outside" by it and would be bound by its own
 *    spelling, which bwrap follows.
 *
 * The check canonicalises (realpath plus the missing tail), so a symlink
 * is judged by what it points at.  FALSE, with CLAWT_ERROR_CONFINEMENT
 * set, means the box must not be built; nothing is dropped quietly.
 */
static gboolean
grant_mode(ClawtSandbox     *sandbox,
           ClawtAgentConfig *config,
           const gchar      *path,
           gboolean          writable,
           gboolean          narrow,
           GError          **error)
{
    if (path == NULL || *path == '\0')
        return TRUE;

    if (refuse_socket_exposure(config, path, error))
        return FALSE;

    if (agent_redirected(sandbox, config, NULL, path))
        return TRUE;

    bind_path(sandbox, path, writable, narrow);
    return TRUE;
}

/* A path the agent must reach: never narrows a writable bind above it. */
static gboolean
grant(ClawtSandbox     *sandbox,
      ClawtAgentConfig *config,
      const gchar      *path,
      gboolean          writable,
      GError          **error)
{
    return grant_mode(sandbox, config, path, writable, FALSE, error);
}

/*
 * A path the daemon itself computed for this agent, bound without the
 * socket question.  Exactly two kinds, both parameters of
 * clawt_agent_confine_build() filled in by the daemon's start code and
 * never read from the workspace or anything else the agent writes:
 *
 *  - @sockets: its link socket and its own agent socket, each the file
 *    and never the directory.  These are what grant() refuses, so they
 *    cannot go through it.
 *  - @state_dir: <daemon.state_dir>/agents/<id>
 *    (clawt_config_agent_state_dir()).  That is inside the link socket's
 *    directory, never an ancestor of it, so the question has one answer
 *    for it; asking would only refuse the callers that hand the daemon's
 *    own state directory in its place.
 *
 * Anything else goes through grant().  A new caller of this is a new
 * hole unless its path is the daemon's own choice in the same way.
 */
static void
grant_daemon_path(ClawtSandbox *sandbox, const gchar *path, gboolean writable)
{
    bind_path(sandbox, path, writable, FALSE);
}

/*
 * The directory a program's package lives in, when it has one.
 *
 * An npm-installed CLI is a script in node_modules/<pkg>/bin that
 * requires the rest of <pkg>: binding only the script gives a box in which
 * the CLI exists and dies on its first require().  Read off the path --
 * the component after the last node_modules, two for an @scope -- rather
 * than by walking up looking for package.json, which would find one in a
 * home directory and bind all of it.  NULL for anything else, which is
 * the common case of a single native binary.
 */
static gchar *
package_root(const gchar *real)
{
    const gchar *marker = "/node_modules/";
    const gchar *found = NULL;
    const gchar *p = real;
    const gchar *name;
    const gchar *end;

    while ((p = strstr(p, marker)) != NULL) {
        found = p;
        p += strlen(marker);
    }

    if (found == NULL)
        return NULL;

    name = found + strlen(marker);
    end = strchr(name, '/');

    if (end != NULL && name[0] == '@')
        end = strchr(end + 1, '/');

    if (end == NULL)
        return NULL;

    return g_strndup(real, (gsize)(end - real));
}

/*
 * The interpreter a script names on its #! line, as written -- a path, or
 * a name for PATH -- or NULL.
 *
 * `#!/usr/bin/env node` is how every npm CLI starts, and env finds node on
 * PATH -- which, for a node from nvm or Homebrew, is a directory under
 * $HOME the box would otherwise not contain.
 */
static gchar *
script_interpreter(const gchar *path)
{
    gchar head[256];
    gssize length;
    gint fd;
    g_autofree gchar *dir = NULL;
    g_auto(GStrv) words = NULL;
    gchar *newline;
    const gchar *program;

    /*
     * Only the first line, read as bytes.  The thing being looked at is
     * as often a 200 MB native CLI as a script, and reading the whole of
     * it on every agent start to learn it has no #! is a cost with
     * nothing to show for it.
     */
    /* A program an agent named can be a FIFO: opened without waiting. */
    dir = g_path_get_dirname(path);
    fd = clawt_beneath_open(dir, path, TRUE, NULL, NULL);
    if (fd < 0)
        return NULL;

    length = read(fd, head, sizeof(head) - 1);
    close(fd);
    if (length < 0)
        return NULL;
    head[length] = '\0';

    if (length < 3 || head[0] != '#' || head[1] != '!')
        return NULL;

    newline = strchr(head, '\n');
    if (newline != NULL)
        *newline = '\0';

    words = g_strsplit_set(head + 2, " \t", -1);
    if (words == NULL || words[0] == NULL)
        return NULL;

    program = g_strstrip(words[0]);

    if (g_str_has_suffix(program, "/env")) {
        guint i;

        for (i = 1; words[i] != NULL; i++) {
            if (*words[i] == '\0' || words[i][0] == '-')
                continue;

            return g_strdup(words[i]);
        }

        return NULL;
    }

    return g_strdup(program);
}

static void
say_left_out(ClawtAgentConfig *config, const gchar *who, const gchar *path)
{
    g_warning("agent %s: %s names %s, which is not in its box and was left "
              "out: the agent can write that. If it is needed, name the "
              "path in runtime.confine_paths",
              clawt_agent_config_get_id(config), who, path);
}

static gboolean grant_program(ClawtSandbox     *sandbox,
                              ClawtAgentConfig *config,
                              const gchar      *program,
                              guint             depth,
                              GError          **error);

/*
 * A command the agent wrote: in its .mcp.json, or on the #! line of a
 * script it can write.  @who says which, for the log.
 *
 * A name with no slash is looked up on the daemon's PATH, and what that
 * finds is the operator's own install: npx from an nvm under the home
 * directory is how most MCP servers start.  Unless it is found where the
 * agent can write.  Then, like any path the agent spells out, it is only
 * used if the box holds it already, and so is each interpreter after it --
 * also of a script the agent can only read, which another agent may be
 * able to write.
 */
static gboolean
grant_agent_program(ClawtSandbox     *sandbox,
                    ClawtAgentConfig *config,
                    const gchar      *who,
                    const gchar      *program,
                    guint             depth,
                    GError          **error)
{
    g_autofree gchar *found = NULL;
    g_autofree gchar *real = NULL;
    g_autofree gchar *interpreter = NULL;
    gboolean writable = FALSE;

    if (program == NULL || *program == '\0' || depth > 2)
        return TRUE;

    if (strchr(program, '/') == NULL) {
        found = g_find_program_in_path(program);

        if (found == NULL)
            return TRUE;

        real = clawt_canonicalize_missing(found);

        if ((!clawt_sandbox_path_grant(sandbox, real, &writable) ||
             !writable) && !agent_placed_link(sandbox, NULL, found))
            return grant_program(sandbox, config, program, depth, error);
    } else {
        /* A socket still refuses the box, before anything else is asked. */
        if (refuse_socket_exposure(config, program, error))
            return FALSE;

        /* Relative: found from the workspace, which the box holds. */
        found = g_path_is_absolute(program)
            ? g_strdup(program)
            : g_build_filename(clawt_sandbox_get_root(sandbox), program,
                               NULL);

        if (!g_file_test(found, G_FILE_TEST_EXISTS))
            return TRUE;
    }

    if (!agent_may_name(sandbox, found)) {
        say_left_out(config, who, found);
        return TRUE;
    }

    interpreter = script_interpreter(found);

    return grant_agent_program(sandbox, config, who, interpreter, depth + 1,
                               error);
}

/*
 * Makes a program runnable inside the box: the name it is called by, the
 * file that name resolves to, its package if it is one, and its
 * interpreter if it is a script.  System paths are already there and add
 * nothing.
 *
 * Every one of those goes through grant(), so each is asked whether it
 * shows a socket: the name as found, its resolved file, the package root
 * and, through the recursion, the interpreter and whatever that resolves
 * to.  FALSE with @error set stops at the first refusal.
 */
static gboolean
grant_program(ClawtSandbox     *sandbox,
              ClawtAgentConfig *config,
              const gchar      *program,
              guint             depth,
              GError          **error)
{
    g_autofree gchar *found = NULL;
    g_autofree gchar *real = NULL;
    g_autofree gchar *package = NULL;
    g_autofree gchar *interpreter = NULL;
    gboolean writable = FALSE;

    if (program == NULL || *program == '\0' || depth > 2)
        return TRUE;

    /*
     * The command as written, when it is a path.  A relative name is
     * only ever looked up on PATH, and what that finds is asked below.
     */
    if (strchr(program, '/') != NULL &&
        refuse_socket_exposure(config, program, error))
        return FALSE;

    found = g_path_is_absolute(program) ? g_strdup(program)
                                        : g_find_program_in_path(program);

    /* Its own warning, once, rather than one for each path below. */
    if (found == NULL || agent_redirected(sandbox, config, NULL, found))
        return TRUE;

    real = clawt_canonicalize_missing(found);

    /*
     * The name as the CLI will be called by, so PATH lookups inside the
     * box find it -- bwrap follows a symlinked source, so this puts the
     * real file at the link's own spelling -- and the real file at its own
     * path, so a program that finds its siblings through /proc/self/exe
     * finds them.
     */
    if (!grant(sandbox, config, found, FALSE, error) ||
        !grant(sandbox, config, real, FALSE, error))
        return FALSE;

    /*
     * A bind is of the canonical path, so a CLI installed as a symlink
     * on PATH -- ~/.local/bin/claude into a versions directory -- had
     * its target in the box and its name missing: libreclaw found it
     * outside and the exec inside said "No such file or directory".
     * Only a link: no bind, and both ends were asked above.
     */
    clawt_sandbox_add_symlink(sandbox, found);

    if (real != NULL) {
        package = package_root(real);

        if (!grant(sandbox, config, package, FALSE, error))
            return FALSE;
    }

    interpreter = script_interpreter(real != NULL ? real : found);

    /* A script the agent can write has the agent's #! line. */
    if (real != NULL && clawt_sandbox_path_grant(sandbox, real, &writable) &&
        writable)
        return grant_agent_program(sandbox, config, real, interpreter,
                                   depth + 1, error);

    if (interpreter != NULL &&
        !grant_program(sandbox, config, interpreter, depth + 1, error))
        return FALSE;

    return TRUE;
}

/*
 * Whether @path is, canonically, one of the sockets the daemon hands this
 * agent (@sockets of clawt_agent_confine_build()).
 *
 * The daemon's own servers in .mcp.json -- clawtilla, a connector relay,
 * the desktop tools -- carry `--socket <the agent's own socket>`, which
 * is a path the socket check refuses by design.  That one path, exactly,
 * is no exposure: the box binds it anyway, writable, below.  Compared
 * canonically, so a link to it is the same answer; anything else under
 * agent-sockets/ -- another agent's socket -- or daemon.sock is not in
 * the list and is still refused.
 */
static gboolean
is_own_socket(const gchar *path, const gchar * const *sockets)
{
    g_autofree gchar *canon = NULL;
    guint i;

    if (path == NULL || sockets == NULL)
        return FALSE;

    canon = clawt_canonicalize_missing(path);

    for (i = 0; canon != NULL && sockets[i] != NULL; i++) {
        g_autofree gchar *own = clawt_canonicalize_missing(sockets[i]);

        if (g_strcmp0(canon, own) == 0)
            return TRUE;
    }

    return FALSE;
}

/* The `mcpServers` of a .mcp.json in the workspace, or NULL. */
static JsonObject *
read_mcp_servers(const gchar *workspace)
{
    g_autofree gchar *path = g_build_filename(workspace, ".mcp.json", NULL);
    g_autofree gchar *text = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonNode *root;
    JsonNode *servers;

    /*
     * The agent's own file, and links are never followed here: this is
     * the reading that decides what goes into its box.
     */
    if (!clawt_beneath_read(workspace, path, FALSE, CLAWT_BENEATH_TEXT_MAX,
                            &text, NULL, NULL) ||
        !json_parser_load_from_data(parser, text, -1, NULL))
        return NULL;

    root = json_parser_get_root(parser);

    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root) ||
        json_node_get_object(root) == NULL)
        return NULL;

    servers = json_object_get_member(json_node_get_object(root),
                                     "mcpServers");

    if (servers == NULL || !JSON_NODE_HOLDS_OBJECT(servers) ||
        json_node_get_object(servers) == NULL)
        return NULL;

    return json_object_ref(json_node_get_object(servers));
}

/*
 * The programs and files of @servers.
 *
 * With @ours they are the daemon's own, computed from the configuration:
 * each command is made runnable and each absolute argument that exists is
 * bound read-only -- a config file, a token file.  Otherwise they are the
 * workspace file's, which the agent writes, and nothing is added to the
 * box but a program found on the operator's PATH.
 *
 * Either way a command or argument that names the socket directory, a
 * socket, or a link to either refuses the whole box (VENTURE #90): the
 * server is not dropped, and the agent is not started without its
 * confinement.  The one exception is an argument that is exactly a socket
 * in @sockets, the daemon's own grant to this agent (is_own_socket()).
 */
static gboolean
grant_mcp_servers(ClawtSandbox        *sandbox,
                  ClawtAgentConfig    *config,
                  JsonObject          *servers,
                  gboolean             ours,
                  const gchar * const *sockets,
                  GError             **error)
{
    g_autoptr(GList) members = json_object_get_members(servers);
    GList *l;

    for (l = members; l != NULL; l = l->next) {
        const gchar *name = l->data;
        g_autofree gchar *who = g_strdup_printf(
            "its .mcp.json server '%s'", name);
        JsonNode *node = json_object_get_member(servers, name);
        JsonObject *server;
        JsonNode *member;

        if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
            continue;

        server = json_node_get_object(node);

        if (server == NULL)
            continue;

        member = json_object_get_member(server, "command");

        if (member != NULL && JSON_NODE_HOLDS_VALUE(member) &&
            json_node_get_value_type(member) == G_TYPE_STRING) {
            const gchar *command = json_node_get_string(member);

            if (!(ours ? grant_program(sandbox, config, command, 0, error)
                       : grant_agent_program(sandbox, config, who, command,
                                             0, error))) {
                g_prefix_error(error, ".mcp.json server '%s', command: ",
                               name);
                return FALSE;
            }
        }

        member = json_object_get_member(server, "args");

        if (member != NULL && JSON_NODE_HOLDS_ARRAY(member)) {
            JsonArray *args = json_node_get_array(member);
            guint i;

            for (i = 0; args != NULL && i < json_array_get_length(args);
                 i++) {
                JsonNode *arg = json_array_get_element(args, i);
                const gchar *text;

                if (arg == NULL || !JSON_NODE_HOLDS_VALUE(arg) ||
                    json_node_get_value_type(arg) != G_TYPE_STRING)
                    continue;

                text = json_node_get_string(arg);

                if (text == NULL || !g_path_is_absolute(text))
                    continue;

                /* The agent's own socket: bound by the sockets loop. */
                if (is_own_socket(text, sockets))
                    continue;

                /*
                 * grant() canonicalises before it asks, so a link in the
                 * workspace is judged by the directory it names.
                 */
                if (ours ? !grant(sandbox, config, text, FALSE, error)
                         : refuse_socket_exposure(config, text, error)) {
                    g_prefix_error(error, ".mcp.json server '%s', "
                                   "argument %u: ", name, i);
                    return FALSE;
                }

                if (!ours && g_file_test(text, G_FILE_TEST_EXISTS) &&
                    !agent_may_name(sandbox, text))
                    say_left_out(config, who, text);
            }
        }
    }

    return TRUE;
}

/*
 * What the CLI starts from .mcp.json, inside the box.
 *
 * The daemon's own servers first, from the configuration and never read
 * back from the file: their programs live in a build tree or an install
 * the box would not otherwise hold, and an `mcp` integration names what
 * the operator chose.  Then the file, for the servers the agent added.
 */
static gboolean
grant_mcp_targets(ClawtSandbox        *sandbox,
                  ClawtAgentConfig    *config,
                  const gchar         *workspace,
                  const gchar         *state_dir,
                  const gchar * const *sockets,
                  GError             **error)
{
    g_autoptr(ClawtFilePlan) plan =
        clawt_file_plan_new(clawt_agent_config_get_id(config));
    g_autoptr(JsonObject) ours = NULL;
    g_autoptr(JsonObject) theirs = NULL;

    if (!clawt_workspace_plan_mcp_config(
            clawt_agent_config_get_config(config), config, NULL,
            state_dir != NULL ? state_dir : workspace, plan, error))
        return FALSE;

    ours = clawt_file_plan_dup_mcp_servers(plan);

    if (ours != NULL &&
        !grant_mcp_servers(sandbox, config, ours, TRUE, sockets, error))
        return FALSE;

    /* Its CLI is given clawtilla's servers alone: nothing to bind for. */
    if (clawt_agent_confine_tools_wanted(config))
        return TRUE;

    theirs = read_mcp_servers(workspace);

    return theirs == NULL ||
           grant_mcp_servers(sandbox, config, theirs, FALSE, sockets, error);
}

/* ── A connector's credential ────────────────────────────────────── */

GStrv
clawt_agent_confine_connector_paths(ClawtAgentConfig *config)
{
    ClawtConfig *fleet;
    g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) bindings = NULL;
    g_autofree gchar *secrets_dir = NULL;
    guint i;

    g_return_val_if_fail(config != NULL, NULL);

    fleet = clawt_agent_config_get_config(config);

    if (fleet != NULL) {
        secrets_dir = clawt_config_get_path_value(fleet, "secrets.dir");
        bindings = clawt_integration_resolve_for_agent(fleet, config);
    }

    /*
     * Exactly the connectors the agent's .mcp.json names, because that is
     * what decides which relays its CLI starts: the same resolution the
     * workspace writer walks, never the secrets directory as a whole and
     * never a connector scoped to somebody else.
     */
    for (i = 0; secrets_dir != NULL && bindings != NULL && i < bindings->len;
         i++) {
        ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);
        const gchar *name = clawt_integration_binding_get_name(binding);
        const gchar *configured;
        g_autofree gchar *dir = NULL;

        if (g_strcmp0(clawt_integration_binding_get_info(binding)->id,
                      "connector") != 0 || name == NULL)
            continue;

        /*
         * The connector's own directory, whether or not anything is in
         * it yet: a directory bind sees what the daemon renames into it
         * later -- a renewal, or the first connect after the agent
         * started -- where a file bind is frozen at the box's start.
         */
        dir = clawt_connector_token_dir(secrets_dir, name);
        g_ptr_array_add(out, g_strdup(dir));

        /*
         * A token_file somebody chose outside it -- a key written by
         * hand, a broker's key -- is the file itself, which a change
         * reaches at the agent's next start.  Only a file: a directory
         * named here would hand over whatever else is in it.
         */
        configured = clawt_integration_binding_get_string(binding,
                                                          "token_file");

        if (configured != NULL && *configured != '\0' &&
            !clawt_path_is_within(configured, dir) &&
            !g_file_test(configured, G_FILE_TEST_IS_DIR))
            g_ptr_array_add(out, g_strdup(configured));
    }

    /*
     * And the catalogue overlay, when the agent holds any connector: the
     * relay looks its provider up there, and a provider defined only in
     * a file of the person's own was "a provider clawtilla does not
     * know" inside a box whose home is empty.  Catalogue entries are
     * descriptions, not secrets.
     */
    if (out->len > 0) {
        g_autofree gchar *overlay =
            clawt_config_get_path_value(fleet, "connectors.dir");

        if (overlay != NULL && *overlay != '\0')
            g_ptr_array_add(out, g_steal_pointer(&overlay));
    }

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

gboolean
clawt_agent_confine_prepare_connector_secrets(ClawtAgentConfig  *config,
                                              GError           **error)
{
    ClawtConfig *fleet;
    g_autofree gchar *secrets_dir = NULL;
    g_autofree gchar *root = NULL;
    g_auto(GStrv) paths = NULL;
    guint i;

    g_return_val_if_fail(config != NULL, FALSE);

    fleet = clawt_agent_config_get_config(config);

    if (fleet == NULL)
        return TRUE;

    secrets_dir = clawt_config_get_path_value(fleet, "secrets.dir");

    if (secrets_dir == NULL)
        return TRUE;

    root = g_build_filename(secrets_dir, "connectors", NULL);
    paths = clawt_agent_confine_connector_paths(config);

    /*
     * Made now, empty and 0700, for the same reason the list names them
     * whether or not they exist: bwrap will not bind a missing source,
     * and a directory that appears after the box was built is not in
     * it.  Only the directories under connectors/; a file somebody named
     * is theirs to create.
     */
    for (i = 0; paths != NULL && paths[i] != NULL; i++) {
        if (!clawt_path_is_within(paths[i], root))
            continue;

        if (!clawt_ensure_dir(secrets_dir, 0700, error) ||
            !clawt_ensure_dir(root, 0700, error) ||
            !clawt_ensure_dir(paths[i], 0700, error))
            return FALSE;
    }

    return TRUE;
}

/* ── The box ─────────────────────────────────────────────────────── */

/*
 * A path as the host has it: "~", $HOME and the $XDG_* variables
 * expanded the way a mount's source is (clawt_expand_path(), which is
 * what clawt_mount_resolved_source() mounts), then symlinks resolved
 * where it exists.  Expanding only a leading "~" let `source: $HOME`
 * pass the login check as a literal relative path and be copied into a
 * rehearsal (security review of #148, round 3).
 */
static gchar *
confine_canonical(const gchar *path)
{
    g_autofree gchar *expanded = NULL;
    char *real;

    if (path == NULL)
        return NULL;

    expanded = clawt_expand_path(path);
    if (expanded == NULL)
        return NULL;

    real = realpath(expanded, NULL);
    if (real != NULL) {
        gchar *out = g_strdup(real);

        free(real);
        return out;
    }

    return clawt_normalize_path_lexically(expanded);
}

gboolean
clawt_agent_confine_mount_covers_login(ClawtAgentConfig *config,
                                       const gchar      *source)
{
    g_return_val_if_fail(config != NULL, FALSE);

    return clawt_agent_config_get_rehearsal_id(config) != NULL &&
           clawt_agent_confine_path_holds_login(config, source);
}

gboolean
clawt_agent_confine_path_holds_login(ClawtAgentConfig *config,
                                     const gchar      *source)
{
    g_auto(GStrv) logins = NULL;
    g_autofree gchar *mine = NULL;
    guint i;

    g_return_val_if_fail(config != NULL, FALSE);

    if (source == NULL)
        return FALSE;

    mine = confine_canonical(source);
    logins = clawt_agent_confine_login_paths(config);

    for (i = 0; mine != NULL && logins != NULL && logins[i] != NULL; i++) {
        g_autofree gchar *login = confine_canonical(logins[i]);

        if (login == NULL)
            continue;

        /* Above it (the home directory) or inside it (its history). */
        if (clawt_path_is_within(login, mine) ||
            clawt_path_is_within(mine, login))
            return TRUE;
    }

    return FALSE;
}

ClawtSandbox *
clawt_agent_confine_build(ClawtAgentConfig     *config,
                          const gchar          *state_dir,
                          GPtrArray            *mounts,
                          const gchar * const  *sockets,
                          const gchar          *libreclaw,
                          GError              **error)
{
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GPtrArray) own_mounts = NULL;
    g_autofree gchar *workspace = NULL;
    g_auto(GStrv) extra = NULL;
    guint i;

    g_return_val_if_fail(config != NULL, NULL);

    workspace = clawt_agent_config_get_workspace(config);

    if (workspace == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                            "runtime.confine: bwrap needs a workspace to "
                            "put the agent in, and this one has none");
        return NULL;
    }

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, workspace);

    /*
     * The network, from runtime.network, decided here with the binds so
     * the box and the setting cannot disagree.  Open shares the
     * machine's; gated and none get a namespace of their own with only
     * loopback in it, and the process runtime adds the relay that makes
     * the egress gate and the broker reachable from there.
     */
    clawt_sandbox_set_allow_network(
        sandbox, clawt_agent_config_get_enum(config, "runtime.network") ==
                 CLAWT_RUNTIME_NETWORK_OPEN);
    clawt_sandbox_set_private_home(sandbox, g_get_home_dir());
    clawt_sandbox_set_agent_confined(sandbox, TRUE);

    /*
     * The state directory: the rendered config.yaml libreclaw is started
     * with, the session store, the usage database, the link token and the
     * credential files it reads.  Usually the workspace itself, in which
     * case it is already in.
     */
    grant_daemon_path(sandbox, state_dir, TRUE);

    /*
     * And what it is started from (clawt-agent-launch.h), as a directory
     * so that a renewed file is seen in the box.  Read-only, except where
     * libreclaw's own configuration is in it: libreclaw keeps its Matrix
     * place and its restart note beside that, and the CLI in this box has
     * no tool to write a file with.
     */
    if (state_dir != NULL) {
        g_autofree gchar *launch = clawt_agent_launch_dir(state_dir);

        grant_daemon_path(sandbox, launch,
                          clawt_agent_confine_tools_wanted(config));
    }

    /*
     * The mounts the agent is told about, at their host spelling --
     * because its own tools run here and read the host path, which is
     * what clawt_computer_describe_mounts() tells it.  In the mode they
     * were declared in: a mount bound wider than it was written is the
     * direction that costs something.
     */
    if (mounts == NULL) {
        own_mounts = clawt_agent_config_get_mounts(config);
        mounts = own_mounts;
    }

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        ClawtMountType type = clawt_mount_get_mount_type(mount);

        /*
         * A volume name and a tmpfs have no host path.  Anything else
         * is bound as given, which is how a mount of the runtime
         * directory undoes the per-agent socket isolation.
         */
        if (type == CLAWT_MOUNT_VOLUME || type == CLAWT_MOUNT_TMPFS)
            continue;

        /*
         * A copy's mount over the CLI's login (fix-check of #148): the
         * home directory, or anything holding or held by a login path.
         * Mounts are bound after the private login, so one of these put
         * the live login, history and credential back in front of the
         * copy -- read-only, but a read of the live credential is the
         * thing the private login is for.  Left out, and said once.
         */
        if (clawt_agent_confine_mount_covers_login(config,
                clawt_mount_get_source(mount))) {
            g_message("rehearsal copy %s: the mount of %s is left out, "
                      "because it holds the CLI's login",
                      clawt_agent_config_get_id(config),
                      clawt_mount_get_source(mount));
            continue;
        }

        /* Asked with the mounts still to come: any may hold the link. */
        if (agent_redirected(sandbox, config, mounts,
                             clawt_mount_get_source(mount)))
            continue;

        /* Declared in a mode, so a read-only one narrows (VENTURE #753). */
        if (!grant_mode(sandbox, config, clawt_mount_get_source(mount),
                        clawt_mount_get_mode(mount) == CLAWT_MOUNT_MODE_RW,
                        TRUE, error))
            return NULL;
    }

    /*
     * The CLI's login: the agent's own copy of it, writable, where the CLI
     * looks for the real one (VENTURE #973).  The real one bound writable
     * let an agent leave a hook or an MCP server that the operator's own
     * CLI and every other agent on that login then ran outside the box.
     * The daemon carries a refreshed token between the two
     * (clawt-agent-login.c).
     *
     * A directory that would show a socket still refuses the box, as an
     * account's config_dir always has: its skills are bound from there.
     */
    {
        g_auto(GStrv) logins = clawt_agent_confine_login_paths(config);
        g_autoptr(ClawtLoginPlan) plan = clawt_login_plan_new(config);

        for (i = 0; logins != NULL && logins[i] != NULL; i++) {
            if (refuse_socket_exposure(config, logins[i], error))
                return NULL;
        }

        if (plan != NULL)
            clawt_login_plan_add_binds(plan, sandbox);
    }

    /*
     * The AI CLI itself, found the way ai-glib will find it inside: by
     * asking the client class, which knows its binary's name and the
     * variable that overrides it.
     */
    {
        const gchar *provider =
            clawt_agent_config_get_string(config, "model.provider");
        const gchar *cli = lc_provider_type_normalize(provider, "agent");
        /*
         * No probe for a provider libreclaw refuses: building one for
         * NULL would grant Claude Code's program to an agent that runs
         * nothing.
         */
        g_autoptr(AiCliClient) probe = (provider == NULL || cli != NULL)
            ? lc_client_factory_new(cli, NULL, NULL, NULL, FALSE) : NULL;

        if (probe != NULL) {
            g_autofree gchar *executable =
                ai_cli_client_resolve_executable(probe, NULL);

            if (!grant_program(sandbox, config, executable, 0, error))
                return NULL;
        }

        /*
         * claude-tmux drives the CLI through tmux, which has to be in the
         * box too; it is nearly always in /usr and costs nothing then.
         */
        if (g_strcmp0(cli, "claude-tmux") == 0 &&
            !grant_program(sandbox, config, "tmux", 0, error))
            return NULL;
    }

    /*
     * What the operator named, read-only.  Before .mcp.json is read: this
     * is how a server the agent added is allowed a path outside its box.
     */
    extra = clawt_agent_config_get_string_list(config,
                                               "runtime.confine_paths");

    for (i = 0; extra != NULL && extra[i] != NULL; i++) {
        g_autofree gchar *expanded = clawt_expand_path(extra[i]);

        /*
         * The same hole as a mount: these are bound read-only into the
         * box.  Refused even when the path does not exist yet, because
         * grant() would skip it today and bind it the day it appears.
         */
        if (refuse_socket_exposure(config, extra[i], error))
            return NULL;

        if (!g_file_test(expanded, G_FILE_TEST_EXISTS)) {
            g_warning("agent %s: runtime.confine_paths names %s, which "
                      "does not exist; it is left out of the sandbox",
                      clawt_agent_config_get_id(config), expanded);
            continue;
        }

        if (!grant(sandbox, config, expanded, FALSE, error))
            return NULL;
    }

    if (!grant_program(sandbox, config, libreclaw, 0, error) ||
        !grant_mcp_targets(sandbox, config, workspace, state_dir, sockets,
                           error))
        return NULL;

    /*
     * Each granted connector's credential, read-only, one by one.  The
     * relay its CLI starts runs in here and reads the credential itself;
     * the rest of secrets.dir -- other agents' connectors, the OAuth
     * registrations under connector-auth/, every other secret -- stays
     * outside, under the empty home.  Granted through the one sandbox,
     * so the predicate (clawt_sandbox_path_is_allowed()) and the argv
     * say the same thing about each path.
     */
    /*
     * The integration broker's key arrives here too, and only through
     * here: the gateway connector the config loader makes for this agent
     * (clawt_broker_connector_nodes()) is a connector scoped to it, whose
     * token_file is <state_dir>/broker/keys/<target>.json -- bound as
     * that one file, nothing else of <state_dir>/broker, which is the
     * isolation Jentic One's documentation asks for.  One list, so the
     * broker's key and every other connector's cannot be bound by rules
     * that drift apart.
     */
    {
        g_auto(GStrv) secrets = clawt_agent_confine_connector_paths(config);

        for (i = 0; secrets != NULL && secrets[i] != NULL; i++) {
            if (!grant(sandbox, config, secrets[i], FALSE, error))
                return NULL;
        }
    }

    /*
     * The daemon's sockets, writable because connect() on a unix socket is
     * a write.  Each socket rather than the directory holding it: that
     * directory holds every agent's link and the operator's IPC socket.
     * With the state directory, the only binds that skip the socket
     * check: these are the sockets it guards, and they come from the
     * daemon, never the workspace.
     */
    for (i = 0; sockets != NULL && sockets[i] != NULL; i++)
        grant_daemon_path(sandbox, sockets[i], TRUE);

    /*
     * A display computer's screen is not granted here (0.51.4): its X
     * socket's number is only known once the display starts, and the
     * directories that hold it are not the agent's to have -- the X
     * socket directory holds the operator's own X server, gowl's runtime
     * directory its control sockets.  The process runtime binds the one
     * socket at each start (clawt_process_runtime_set_display_binds()).
     */

    /*
     * On a host computer the operator has already said what is
     * off-limits, and the agent is told so; those are denied in this box
     * as well, so the sentence is true of its own tools too.
     */
    if (clawt_agent_config_get_enum(config, "computer.type") ==
            CLAWT_COMPUTER_HOST ||
        clawt_agent_config_get_enum(config, "computer.type") ==
            CLAWT_COMPUTER_DISPLAY) {
        g_auto(GStrv) deny = clawt_agent_config_get_string_list(
            config, "computer.host.deny_paths");

        for (i = 0; deny != NULL && deny[i] != NULL; i++) {
            g_autofree gchar *expanded = clawt_expand_path(deny[i]);

            clawt_sandbox_add_deny_path(sandbox, expanded);
        }
    }

    return g_steal_pointer(&sandbox);
}

/* ── What the clients say ────────────────────────────────────────── */

const gchar *
clawt_agent_confine_label(void)
{
    return "Sandbox its own tools (bubblewrap)";
}

const gchar *
clawt_agent_confine_explanation(void)
{
    return "Runs the agent's CLI -- its own Bash, Read and Write, and its "
           "MCP servers -- inside bubblewrap, which can reach only its "
           "workspace, its mounts and its login. Takes effect at its next "
           "start. Without bubblewrap installed the agent is disabled "
           "(shadow), never run unconfined.";
}

const gchar *
clawt_agent_confine_tools_label(void)
{
    return "Confine the agent's own tools to this computer";
}

const gchar *
clawt_agent_confine_tools_explanation(void)
{
    return "The agent's built-in shell and file tools are turned off; it "
           "works only through its computer. For claude-code, claude-tmux, "
           "grok-build and opencode, on a container, VM or host computer. "
           "Takes effect at the agent's next reset.";
}

const gchar *
clawt_agent_confine_tools_reset_note(void)
{
    return "Its CLI's tools and its prompt change, so this takes effect when "
           "the agent is reset. Reset it now?";
}

const gchar *
clawt_agent_confine_tools_badge(void)
{
    return "confined";
}

const gchar *
clawt_agent_confine_notice(const gchar *mode,
                           const gchar *runtime_type,
                           gboolean     available)
{
    if (g_strcmp0(mode, "bwrap") != 0)
        return NULL;

    if (g_strcmp0(runtime_type, "embedded") == 0)
        return "An embedded agent runs inside the daemon and cannot be "
               "sandboxed, so it is disabled (shadow) until its runtime is "
               "process or this is turned off.";

    if (!available)
        return "bubblewrap is not installed where the daemon runs, so "
               "this agent is disabled (shadow) until it is. Install "
               "bubblewrap (Fedora: bubblewrap) or turn this off.";

    return NULL;
}
