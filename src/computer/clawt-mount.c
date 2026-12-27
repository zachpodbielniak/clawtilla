/*
 * clawt-mount.c - A host path shared into an agent's computer
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "computer/clawt-mount.h"

#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

struct _ClawtMount {
    gint            ref_count;

    gchar          *source;
    gchar          *target;
    gchar          *size;

    ClawtMountMode  mode;
    ClawtMountType  type;
    ClawtRelabel    relabel;

    gboolean        create;
    gboolean        required;

    /*
     * Who the mount is for, read only from `defaults.mounts`. A mount an
     * agent declared for itself is already agent-scoped, so these stay
     * at ALL/NULL there and clawt_mount_covers() answers TRUE.
     */
    ClawtScope      scope;
    GStrv           agents;
    GStrv           teams;
};

static ClawtMount *
clawt_mount_ref(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);
    return self;
}

G_DEFINE_BOXED_TYPE(ClawtMount, clawt_mount, clawt_mount_ref, clawt_mount_free)

ClawtMount *
clawt_mount_new(const gchar *source, const gchar *target)
{
    ClawtMount *self;

    g_return_val_if_fail(target != NULL, NULL);

    self = g_new0(ClawtMount, 1);
    self->ref_count = 1;
    self->source = g_strdup(source);
    self->target = g_strdup(target);

    /*
     * Read-only by default.  An agent that only needs to read your notes
     * should not be able to rewrite them, and the safe default is the one
     * that has to be overridden deliberately.
     */
    self->mode = CLAWT_MOUNT_MODE_RO;
    self->type = CLAWT_MOUNT_BIND;
    self->relabel = CLAWT_RELABEL_NONE;
    self->create = FALSE;
    self->required = TRUE;

    /*
     * ALL, so a mount that says nothing about scope is a default in the
     * ordinary sense of the word.
     *
     * SELECTED would be the fail-closed choice and is wrong here. The
     * safe direction for a *credential* is nobody -- which is why an
     * unrecognised integration scope reaches nobody -- but a list
     * somebody wrote under `defaults` should mean what the word says,
     * and a shared folder that silently reached no agent would look
     * exactly like the feature not working.
     *
     * The fail-closed rule still applies to a scope that was written and
     * could not be read: see mounts_from_node().
     */
    self->scope = CLAWT_SCOPE_ALL;

    return self;
}

ClawtMount *
clawt_mount_copy(ClawtMount *self)
{
    ClawtMount *copy;

    g_return_val_if_fail(self != NULL, NULL);

    copy = clawt_mount_new(self->source, self->target);
    copy->size = g_strdup(self->size);
    copy->mode = self->mode;
    copy->type = self->type;
    copy->relabel = self->relabel;
    copy->create = self->create;
    copy->required = self->required;
    copy->scope = self->scope;
    copy->agents = g_strdupv(self->agents);
    copy->teams = g_strdupv(self->teams);

    return copy;
}

void
clawt_mount_free(ClawtMount *self)
{
    if (self == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;

    g_free(self->source);
    g_free(self->target);
    g_free(self->size);
    g_strfreev(self->agents);
    g_strfreev(self->teams);
    g_free(self);
}

const gchar *
clawt_mount_get_source(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->source;
}

const gchar *
clawt_mount_get_target(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->target;
}

ClawtMountMode
clawt_mount_get_mode(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_MOUNT_MODE_RO);
    return self->mode;
}

ClawtMountType
clawt_mount_get_mount_type(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_MOUNT_BIND);
    return self->type;
}

ClawtRelabel
clawt_mount_get_relabel(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_RELABEL_NONE);
    return self->relabel;
}

const gchar *
clawt_mount_get_size(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->size;
}

gboolean
clawt_mount_get_create(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, FALSE);
    return self->create;
}

gboolean
clawt_mount_get_required(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, TRUE);
    return self->required;
}

void
clawt_mount_set_mode(ClawtMount *self, ClawtMountMode mode)
{
    g_return_if_fail(self != NULL);
    self->mode = mode;
}

void
clawt_mount_set_mount_type(ClawtMount *self, ClawtMountType type)
{
    g_return_if_fail(self != NULL);
    self->type = type;
}

void
clawt_mount_set_relabel(ClawtMount *self, ClawtRelabel relabel)
{
    g_return_if_fail(self != NULL);
    self->relabel = relabel;
}

void
clawt_mount_set_size(ClawtMount *self, const gchar *size)
{
    g_return_if_fail(self != NULL);

    g_free(self->size);
    self->size = g_strdup(size);
}

void
clawt_mount_set_create(ClawtMount *self, gboolean create)
{
    g_return_if_fail(self != NULL);
    self->create = create;
}

void
clawt_mount_set_required(ClawtMount *self, gboolean required)
{
    g_return_if_fail(self != NULL);
    self->required = required;
}

gchar *
clawt_mount_resolved_source(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return clawt_mount_resolve_path(self->source);
}

gchar *
clawt_mount_resolve_path(const gchar *source)
{
    g_autofree gchar *expanded = NULL;
    gchar *real;

    if (source == NULL)
        return NULL;

    expanded = clawt_expand_path(source);

    /*
     * realpath() rather than the literal string, because the resolved path
     * is what gets mounted and what has to be compared against the places an
     * agent must never reach.  A symlink in the source pointing at ~/.ssh is
     * a mount of ~/.ssh however the config spelled it.
     */
    real = realpath(expanded, NULL);
    if (real == NULL)
        return g_steal_pointer(&expanded);

    {
        gchar *owned = g_strdup(real);
        free(real);
        return owned;
    }
}

gchar *
clawt_mount_relabel_refusal(ClawtMount *self)
{
    g_autofree gchar *source = NULL;
    GStatBuf st;

    g_return_val_if_fail(self != NULL, NULL);

    if (self->relabel == CLAWT_RELABEL_NONE)
        return NULL;

    source = clawt_mount_resolved_source(self);
    if (source == NULL)
        return NULL;

    /*
     * A source that is not there yet is not this check's business: with
     * `create` the daemon makes it, owned by this uid, so the relabel
     * will work -- and without, the start fails on the missing path,
     * which is the message that names the actual problem.
     */
    if (g_stat(source, &st) != 0)
        return NULL;

    /*
     * Root can relabel whatever the policy allows, so the failure this
     * refusal exists to name cannot happen.  Whether relabelling a
     * system path as root is *wise* is the admin's own call.
     */
    if (geteuid() == 0)
        return NULL;

    if (st.st_uid == geteuid())
        return NULL;

    return g_strdup_printf(
        "mount %s: 'relabel: %s' makes podman relabel every file under "
        "the source at start, and this daemon (uid %lu) cannot relabel "
        "files owned by uid %lu -- podman would refuse the whole start "
        "with a bare 'operation not permitted'. Set 'relabel: none' on "
        "this mount, or point it at a copy this user owns. Note the "
        "agent's own read and bash tools already run on the host as this "
        "user, so a mount is only needed for commands run inside",
        source,
        clawt_enum_to_nick(CLAWT_TYPE_RELABEL, self->relabel),
        (gulong)geteuid(), (gulong)st.st_uid);
}

gboolean
clawt_mount_list_check_relabel(GPtrArray *mounts, GError **error)
{
    guint i;

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        g_autofree gchar *refusal = clawt_mount_relabel_refusal(
            g_ptr_array_index(mounts, i));

        if (refusal != NULL) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                                refusal);
            return FALSE;
        }
    }

    return TRUE;
}

/*
 * Directories no mount may expose.  Owned here, set by the daemon.
 */
static gchar **forbidden_sources;

/*
 * Canonical socket directories, and the display-directory root, from
 * the running daemon.  Set means clawt_mount_validate() can refuse a
 * mount without a ClawtConfig in hand.  Unset means the socket check
 * does not guess a custom daemon.socket: a config that moved it must
 * not be judged against the default location.  The display root is the
 * parent of clawt_config_display_dir(); with no config remembered, that
 * is ~/.clawtilla/displays.
 */
static gchar **socket_dirs_from_daemon = NULL;
static gchar *display_root_from_daemon = NULL;
static gchar *agent_sockets_from_daemon = NULL;
static gboolean socket_dirs_set = FALSE;

void
clawt_mount_set_forbidden_sources(const gchar * const *paths)
{
    g_strfreev(forbidden_sources);
    forbidden_sources = g_strdupv((gchar **)paths);
}

/*
 * Whether this mount would expose a directory that must stay private.
 *
 * Both directions are checked: mounting the state directory itself is
 * refused, and so is mounting any parent of it, since a parent exposes
 * everything below.
 */
static gboolean
source_is_forbidden(const gchar *source, const gchar **which)
{
    g_autofree gchar *resolved = clawt_canonicalize_missing(source);
    gsize i;

    if (resolved == NULL)
        return FALSE;

    for (i = 0; forbidden_sources != NULL && forbidden_sources[i] != NULL;
         i++) {
        g_autofree gchar *guarded =
            clawt_canonicalize_missing(forbidden_sources[i]);

        if (guarded == NULL)
            continue;

        if (clawt_path_is_within(resolved, guarded) ||
            clawt_path_is_within(guarded, resolved)) {
            *which = forbidden_sources[i];
            return TRUE;
        }
    }

    return FALSE;
}

gboolean
clawt_mount_validate(ClawtMount *self, GError **error)
{
    g_autofree gchar *expanded_source = NULL;

    g_return_val_if_fail(self != NULL, FALSE);

    if (self->target == NULL || self->target[0] == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                            "mount has no target");
        return FALSE;
    }

    /*
     * A relative target is meaningless: there is no working directory to
     * resolve it against inside a container that has not started yet.
     */
    if (!g_path_is_absolute(self->target)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                    "mount target '%s' must be an absolute path",
                    self->target);
        return FALSE;
    }

    if (g_strcmp0(self->target, "/") == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                            "mount target must not be the root directory");
        return FALSE;
    }

    if (strstr(self->target, "/../") != NULL ||
        g_str_has_suffix(self->target, "/..")) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                    "mount target '%s' must not contain '..'",
                    self->target);
        return FALSE;
    }

    /*
     * Before the type dispatch, so it covers every kind of mount that has
     * a source.  It used to sit *inside* the tmpfs branch, guarded by
     * `self->source != NULL` -- which for a tmpfs is already an error two
     * lines below it.  So the one check standing between an agent and
     * `daemon.state_dir` ran only in a case that was refused anyway, and
     * never once for the bind mount somebody would actually write.  The
     * daemon populates the list at start and the header describes the
     * refusal; only the braces were wrong, which is why it read as
     * working.
     */
    if (self->source != NULL) {
        const gchar *which = NULL;

        if (source_is_forbidden(self->source, &which)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                        "'%s' cannot be mounted into a computer: it holds "
                        "%s, which contains every agent's token and "
                        "credentials", self->source, which);
            return FALSE;
        }
    }

    if (self->type == CLAWT_MOUNT_TMPFS) {
        /* A tmpfs starts empty, so a source would have nothing to mean. */
        if (self->source != NULL) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                                "a tmpfs mount takes no source");
            return FALSE;
        }
        return TRUE;
    }

    if (self->type == CLAWT_MOUNT_VOLUME) {
        if (self->source == NULL || self->source[0] == '\0') {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                                "a volume mount needs a volume name as its "
                                "source");
            return FALSE;
        }
        return TRUE;
    }

    if (self->source == NULL || self->source[0] == '\0') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                    "mount of '%s' has no source", self->target);
        return FALSE;
    }

    /*
     * After the daemon has published its socket directories.  Before
     * that, config load checks with the ClawtConfig in hand, which is
     * the one that knows a custom daemon.socket.
     */
    if (socket_dirs_set &&
        clawt_mount_exposes_sockets(self->source, NULL, error))
        return FALSE;

    expanded_source = clawt_expand_path(self->source);

    if (!g_file_test(expanded_source, G_FILE_TEST_EXISTS)) {
        if (self->create) {
            if (!clawt_ensure_dir(expanded_source, 0700, error))
                return FALSE;
        } else if (self->required) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                        "mount source '%s' does not exist; set create: true "
                        "to have it made, or required: false to skip it",
                        expanded_source);
            return FALSE;
        }
    }

    return TRUE;
}

/* ── The name the guest mounts a share by ────────────────────────── */

/*
 * Readable, bounded, and stable.
 *
 * The three matter for different reasons.  Readable, because somebody
 * reading `findmnt` in the guest or `virsh dumpxml` on the host should
 * be able to tell which share they are looking at.  Bounded, because
 * qemu refuses a tag over 36 bytes and refuses the whole *device* with
 * it -- the domain does not start, and the error names a property nobody
 * set by hand.  Stable, because the tag is written into the guest's
 * fstab at first boot and into the domain XML on every provision: a tag
 * that moved would leave the guest mounting something that is not there
 * any more, and `nofail` makes that silent.
 *
 * The hash is always present rather than only when the readable part
 * had to be cut.  It is what makes two different targets produce two
 * different tags, and a branch that only runs for long paths is a branch
 * that is exercised by nobody until the day it matters.
 */
gchar *
clawt_mount_tag(const gchar *target)
{
    g_autofree gchar *digest = NULL;
    g_autoptr(GString) slug = NULL;
    const gchar *p;
    gsize keep;

    g_return_val_if_fail(target != NULL, NULL);

    digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, target, -1);

    /*
     * The common prefix carries no information -- everything clawtilla
     * mounts is under it -- and spending 14 of 36 bytes on it would push
     * the part that identifies the share off the end.
     */
    p = target;

    if (g_str_has_prefix(p, "/mnt/clawtilla/"))
        p += strlen("/mnt/clawtilla/");

    slug = g_string_new(NULL);

    for (; *p != '\0'; p++) {
        if (g_ascii_isalnum(*p) || *p == '-' || *p == '_' || *p == '.')
            g_string_append_c(slug, *p);
        else if (slug->len > 0 && slug->str[slug->len - 1] != '-')
            g_string_append_c(slug, '-');
    }

    while (slug->len > 0 && slug->str[slug->len - 1] == '-')
        g_string_truncate(slug, slug->len - 1);

    if (slug->len == 0)
        g_string_append(slug, "share");

    /* Seven for the hash and its separator, the rest for the name. */
    keep = CLAWT_MOUNT_TAG_MAX - 7;

    if (slug->len > keep)
        g_string_truncate(slug, keep);

    return g_strdup_printf("%s-%.6s", slug->str, digest);
}

GPtrArray *
clawt_mount_merge_defaults(GPtrArray *defaults, GPtrArray *own)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_mount_free);
    g_autoptr(GHashTable) taken = g_hash_table_new(g_str_hash, g_str_equal);
    guint i;

    /*
     * The agent's own targets first, so a default at the same path is
     * skipped rather than added beside it.  Both mounted at one path is
     * refused by validation, so the agent would stop starting -- and the
     * error would name a path the person had deliberately customised.
     */
    for (i = 0; own != NULL && i < own->len; i++) {
        ClawtMount *mount = g_ptr_array_index(own, i);
        const gchar *target = clawt_mount_get_target(mount);

        if (target != NULL)
            g_hash_table_add(taken, (gpointer)target);
    }

    for (i = 0; defaults != NULL && i < defaults->len; i++) {
        ClawtMount *mount = g_ptr_array_index(defaults, i);
        const gchar *target = clawt_mount_get_target(mount);

        if (target != NULL && g_hash_table_contains(taken, target))
            continue;

        g_ptr_array_add(out, clawt_mount_copy(mount));
    }

    for (i = 0; own != NULL && i < own->len; i++)
        g_ptr_array_add(out, clawt_mount_copy(g_ptr_array_index(own, i)));

    return out;
}

ClawtScope
clawt_mount_get_scope(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_SCOPE_ALL);

    return self->scope;
}

void
clawt_mount_set_scope(ClawtMount *self, ClawtScope scope)
{
    g_return_if_fail(self != NULL);

    self->scope = scope;
}

const gchar * const *
clawt_mount_get_agents(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return (const gchar *const *)self->agents;
}

void
clawt_mount_set_agents(ClawtMount *self, const gchar * const *agents)
{
    g_return_if_fail(self != NULL);

    g_strfreev(self->agents);
    self->agents = g_strdupv((GStrv)agents);
}

const gchar * const *
clawt_mount_get_teams(ClawtMount *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return (const gchar *const *)self->teams;
}

void
clawt_mount_set_teams(ClawtMount *self, const gchar * const *teams)
{
    g_return_if_fail(self != NULL);

    g_strfreev(self->teams);
    self->teams = g_strdupv((GStrv)teams);
}

gboolean
clawt_mount_covers(ClawtMount *self, const gchar *agent_id, const gchar *team)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return clawt_scope_covers(self->scope,
                              (const gchar *const *)self->agents,
                              (const gchar *const *)self->teams,
                              agent_id, team);
}

/* The team an agent is on, or NULL. An empty string is not a team. */
static const gchar *
agent_team(ClawtAgentConfig *agent)
{
    const gchar *team = clawt_agent_config_get_string(agent, "team");

    return (team != NULL && *team != '\0') ? team : NULL;
}

static gboolean
fleet_has_agent(GPtrArray *agents, const gchar *id)
{
    guint i;

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(agents, i);

        if (g_strcmp0(clawt_agent_config_get_id(agent), id) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * A team is one somebody declared *or* one an agent claims to be on.
 * Both, because clawt_mount_covers() matches on the string an agent
 * carries rather than on the declaration -- so warning about an
 * undeclared team that agents are nonetheless on would be a warning
 * contradicting what the daemon goes on to do. The team validator is
 * what says the declaration is missing; that is its job, not this one's.
 */
static gboolean
fleet_has_team(GPtrArray *teams, GPtrArray *agents, const gchar *id)
{
    guint i;

    for (i = 0; teams != NULL && i < teams->len; i++) {
        ClawtTeamSpec *spec = g_ptr_array_index(teams, i);

        if (g_strcmp0(spec->id, id) == 0)
            return TRUE;
    }

    for (i = 0; agents != NULL && i < agents->len; i++) {
        if (g_strcmp0(agent_team(g_ptr_array_index(agents, i)), id) == 0)
            return TRUE;
    }

    return FALSE;
}

void
clawt_mount_sort_scope(ClawtConfig          *config,
                       const gchar * const  *who,
                       GStrv                *out_agents,
                       GStrv                *out_teams)
{
    g_autoptr(GPtrArray) agents_out = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) teams_out = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) teams = NULL;
    GPtrArray *agents;
    guint i;

    if (out_agents != NULL)
        *out_agents = NULL;
    if (out_teams != NULL)
        *out_teams = NULL;

    g_return_if_fail(CLAWT_IS_CONFIG(config));

    if (who == NULL)
        return;

    teams = clawt_config_get_teams(config);
    agents = clawt_config_get_agents(config);

    for (i = 0; who[i] != NULL; i++) {
        g_autofree gchar *name = g_strdup(who[i]);

        g_strstrip(name);

        if (*name == '\0')
            continue;

        if (!fleet_has_agent(agents, name) &&
            fleet_has_team(teams, agents, name))
            g_ptr_array_add(teams_out, g_steal_pointer(&name));
        else
            g_ptr_array_add(agents_out, g_steal_pointer(&name));
    }

    if (out_agents != NULL && agents_out->len > 0) {
        g_ptr_array_add(agents_out, NULL);
        *out_agents = (GStrv)g_ptr_array_free(g_steal_pointer(&agents_out),
                                              FALSE);
    }

    if (out_teams != NULL && teams_out->len > 0) {
        g_ptr_array_add(teams_out, NULL);
        *out_teams = (GStrv)g_ptr_array_free(g_steal_pointer(&teams_out),
                                             FALSE);
    }
}

gboolean
clawt_mount_validate_fleet(ClawtConfig *config, GStrv *warnings)
{
    g_autoptr(GPtrArray) found = NULL;
    g_autoptr(GPtrArray) mounts = NULL;
    g_autoptr(GPtrArray) teams = NULL;
    GPtrArray *agents;
    guint i;

    if (warnings != NULL)
        *warnings = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), TRUE);

    found = g_ptr_array_new_with_free_func(g_free);
    mounts = clawt_config_get_default_mounts(config);
    teams = clawt_config_get_teams(config);
    agents = clawt_config_get_agents(config);

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        const gchar *target = clawt_mount_get_target(mount);
        const gchar * const *named;
        guint said = found->len;
        guint j;
        gboolean reaches = FALSE;

        /*
         * `all` covers the fleet by construction and `none` is a parked
         * entry somebody chose to keep. Only `selected` can be wrong
         * about who it names.
         */
        if (clawt_mount_get_scope(mount) != CLAWT_SCOPE_SELECTED)
            continue;

        named = clawt_mount_get_agents(mount);

        for (j = 0; named != NULL && named[j] != NULL; j++) {
            if (fleet_has_agent(agents, named[j]))
                continue;

            if (fleet_has_team(teams, agents, named[j]))
                g_ptr_array_add(found, g_strdup_printf(
                    "shared folder %s lists '%s' under agents:, but '%s' is "
                    "a team. Only agent ids match there, so it reaches "
                    "nobody -- move it to teams:.",
                    target, named[j], named[j]));
            else
                g_ptr_array_add(found, g_strdup_printf(
                    "shared folder %s lists '%s' under agents:, which is "
                    "neither an agent nor a team.", target, named[j]));
        }

        named = clawt_mount_get_teams(mount);

        for (j = 0; named != NULL && named[j] != NULL; j++) {
            if (fleet_has_team(teams, agents, named[j]))
                continue;

            if (fleet_has_agent(agents, named[j]))
                g_ptr_array_add(found, g_strdup_printf(
                    "shared folder %s lists '%s' under teams:, but '%s' is "
                    "an agent. Only team ids match there, so it reaches "
                    "nobody -- move it to agents:.",
                    target, named[j], named[j]));
            else
                g_ptr_array_add(found, g_strdup_printf(
                    "shared folder %s lists '%s' under teams:, which is "
                    "neither a team nor an agent.", target, named[j]));
        }

        for (j = 0; agents != NULL && j < agents->len && !reaches; j++) {
            ClawtAgentConfig *agent = g_ptr_array_index(agents, j);

            reaches = clawt_mount_covers(mount,
                                         clawt_agent_config_get_id(agent),
                                         agent_team(agent));
        }

        /*
         * Only when nothing above already said why. An entry naming one
         * bad id has been explained; repeating the consequence would
         * make the useful line the second one.
         */
        if (!reaches && found->len == said)
            g_ptr_array_add(found, g_strdup_printf(
                "shared folder %s is scoped to selected agents and reaches "
                "none of them.", target));
    }

    if (found->len == 0)
        return TRUE;

    if (warnings != NULL) {
        g_ptr_array_add(found, NULL);
        *warnings = (GStrv)g_ptr_array_free(g_steal_pointer(&found), FALSE);
    }

    return FALSE;
}

/* ── Sockets an operator mount must not uncover ──────────────────── */

/*
 * realpath() of the longest existing prefix, then `.`, `..` and a
 * trailing slash collapsed in whatever was left.  realpath() already
 * collapses those in the part that exists; the lexical pass is what
 * makes a missing tail with `..` in it agree.
 */
static gchar *
canonical_mount_path(const gchar *path)
{
    g_autofree gchar *canon = NULL;

    if (path == NULL || path[0] == '\0')
        return NULL;

    canon = clawt_canonicalize_missing(path);

    if (canon == NULL)
        return NULL;

    return clawt_normalize_path_lexically(canon);
}

static gchar *
runtime_dir_fallback(void)
{
    const gchar *runtime = g_getenv("XDG_RUNTIME_DIR");

    if (runtime != NULL && runtime[0] != '\0')
        return g_strdup(runtime);

    return g_strdup(g_get_user_runtime_dir());
}

/*
 * Parent of clawt_config_display_dir(): <state_dir>/displays.  Every
 * desktop's vncpasswd lives under there.  The agent id is only how the
 * helper spells one desktop; the directory above it does not depend on
 * which agent was named.
 */
static gchar *
display_root_from_helper(ClawtConfig *config)
{
    g_autofree gchar *one = NULL;

    one = clawt_config_display_dir(config, "agent");
    if (one == NULL)
        return NULL;

    return g_path_get_dirname(one);
}

/*
 * Parent of clawt_config_display_dir(NULL). That is also the directory
 * the factory uses when the agent has no fleet config.
 */
static gchar *
display_root_default_raw(void)
{
    g_autofree gchar *one = NULL;

    one = clawt_config_display_dir(NULL, "agent");
    if (one == NULL)
        return NULL;

    return g_path_get_dirname(one);
}

static gchar *
display_root_for(ClawtConfig *config)
{
    if (config != NULL)
        return display_root_from_helper(config);

    if (socket_dirs_set)
        return g_strdup(display_root_from_daemon);

    return display_root_default_raw();
}

/*
 * <socket-dir>/agent-sockets, before canonicalisation.  The name is
 * fixed here.  Where a symlink lands is not: the child check compares
 * canonical paths, so a link to a directory called something else is
 * still the guard.
 */
static gchar *
agent_sockets_beside(const gchar *daemon_socket)
{
    g_autofree gchar *socket_dir = NULL;

    if (daemon_socket == NULL || daemon_socket[0] == '\0')
        return NULL;

    socket_dir = g_path_get_dirname(daemon_socket);
    return g_build_filename(socket_dir, "agent-sockets", NULL);
}

/*
 * The raw agent-sockets path for this check.  A remembered daemon
 * keeps the path it was given; otherwise it is beside the default
 * daemon socket.  Canonicalisation happens at the check, the same way
 * the display root is handled, so a symlink is followed then.
 */
static gchar *
agent_sockets_for(ClawtConfig *config)
{
    g_autofree gchar *daemon_socket = NULL;
    g_autofree gchar *runtime = NULL;

    if (config != NULL) {
        daemon_socket = clawt_config_daemon_socket_path(config);
        return agent_sockets_beside(daemon_socket);
    }

    if (socket_dirs_set)
        return g_strdup(agent_sockets_from_daemon);

    runtime = runtime_dir_fallback();
    daemon_socket = g_build_filename(runtime, "clawtilla", "daemon.sock",
                                     NULL);
    return agent_sockets_beside(daemon_socket);
}

/*
 * The socket directories, the two socket files, and the display
 * directory.  The caller frees the array.  Entries that do not
 * canonicalise are left out.
 */
static GStrv
socket_guards_from(const gchar *daemon_socket,
                   const gchar *link_socket,
                   const gchar *display_root)
{
    g_autoptr(GPtrArray) guards = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *socket_dir = NULL;
    g_autofree gchar *agent_dir = NULL;
    g_autofree gchar *link_dir = NULL;
    gchar *canon;

    if (daemon_socket != NULL) {
        socket_dir = g_path_get_dirname(daemon_socket);
        agent_dir = g_build_filename(socket_dir, "agent-sockets", NULL);
    }

    if (link_socket != NULL)
        link_dir = g_path_get_dirname(link_socket);

    canon = canonical_mount_path(socket_dir);
    if (canon != NULL)
        g_ptr_array_add(guards, canon);

    canon = canonical_mount_path(agent_dir);
    if (canon != NULL)
        g_ptr_array_add(guards, canon);

    canon = canonical_mount_path(link_dir);
    if (canon != NULL)
        g_ptr_array_add(guards, canon);

    canon = canonical_mount_path(daemon_socket);
    if (canon != NULL)
        g_ptr_array_add(guards, canon);

    canon = canonical_mount_path(link_socket);
    if (canon != NULL)
        g_ptr_array_add(guards, canon);

    canon = canonical_mount_path(display_root);
    if (canon != NULL)
        g_ptr_array_add(guards, canon);

    g_ptr_array_add(guards, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&guards), FALSE);
}

static GStrv
socket_guards_for_config(ClawtConfig *config)
{
    g_autofree gchar *daemon_socket = NULL;
    g_autofree gchar *link_socket = NULL;
    g_autofree gchar *display_root = NULL;

    daemon_socket = clawt_config_daemon_socket_path(config);
    link_socket = clawt_config_link_socket_path(config);
    display_root = display_root_from_helper(config);

    return socket_guards_from(daemon_socket, link_socket, display_root);
}

static GStrv
socket_guards_default(void)
{
    g_autofree gchar *runtime = runtime_dir_fallback();
    g_autofree gchar *daemon_socket = NULL;
    g_autofree gchar *link_socket = NULL;
    g_autofree gchar *display_root = NULL;

    daemon_socket = g_build_filename(runtime, "clawtilla", "daemon.sock",
                                     NULL);
    link_socket = g_build_filename(g_get_home_dir(), ".clawtilla",
                                   "agents.sock", NULL);
    display_root = display_root_default_raw();

    return socket_guards_from(daemon_socket, link_socket, display_root);
}

static GStrv
socket_guards(ClawtConfig *config)
{
    if (config != NULL)
        return socket_guards_for_config(config);

    if (socket_dirs_set && socket_dirs_from_daemon != NULL)
        return g_strdupv(socket_dirs_from_daemon);

    return socket_guards_default();
}

void
clawt_mount_use_config_sockets(ClawtConfig *config)
{
    g_autofree gchar *daemon_socket = NULL;

    g_clear_pointer(&socket_dirs_from_daemon, g_strfreev);
    g_clear_pointer(&display_root_from_daemon, g_free);
    g_clear_pointer(&agent_sockets_from_daemon, g_free);
    socket_dirs_set = FALSE;

    if (config == NULL)
        return;

    daemon_socket = clawt_config_daemon_socket_path(config);
    agent_sockets_from_daemon = agent_sockets_beside(daemon_socket);
    display_root_from_daemon = display_root_from_helper(config);
    socket_dirs_from_daemon = socket_guards_for_config(config);
    socket_dirs_set = TRUE;
}

/*
 * Parent of every per-guest vnc-password file.
 *
 * vnc_password_path() builds
 * g_get_user_data_dir()/clawtilla/vms/<agent>/vnc-password. The
 * directory every guest shares is the guard: refusing one agent's
 * name and not the next would leave the other console password
 * mountable. The same call the writer uses, so the guard and the
 * file cannot name two different directories.
 */
static gchar *
vm_vnc_root_raw(void)
{
    return g_build_filename(g_get_user_data_dir(), "clawtilla", "vms", NULL);
}

/*
 * Where qemu:///session keeps the domain XML, passwd= included.
 *
 * clawt-vm-computer.c connects as qemu:///session and lets libvirt
 * store the definition. libvirt reads $XDG_CONFIG_HOME when that
 * value is an absolute path, and $HOME/.config otherwise, then
 * libvirt/qemu under it. g_get_user_config_dir() is that directory
 * once this process has asked, and it is the fallback when the
 * environment does not name an absolute config home. Read on every
 * call: a directory remembered at daemon start is the VENTURE #116
 * trap, a symlink replaced afterwards and never looked at again.
 */
static gchar *
libvirt_qemu_config_dir_raw(void)
{
    const gchar *xdg = g_getenv("XDG_CONFIG_HOME");

    if (xdg != NULL && g_path_is_absolute(xdg))
        return g_build_filename(xdg, "libvirt", "qemu", NULL);

    return g_build_filename(g_get_user_config_dir(), "libvirt", "qemu",
                            NULL);
}

/*
 * Where qemu:///session keeps each running domain's status XML,
 * passwd= included, in run/<domain>.xml.
 *
 * libvirt's session daemon puts it under libvirt/qemu in the user
 * runtime directory: $XDG_RUNTIME_DIR when that is an absolute path,
 * and g_get_user_runtime_dir() otherwise. Read on every call, for the
 * same VENTURE #116 reason as the config directory above.
 */
static gchar *
libvirt_qemu_runtime_dir_raw(void)
{
    const gchar *xdg = g_getenv("XDG_RUNTIME_DIR");

    if (xdg != NULL && g_path_is_absolute(xdg))
        return g_build_filename(xdg, "libvirt", "qemu", NULL);

    return g_build_filename(g_get_user_runtime_dir(), "libvirt", "qemu",
                            NULL);
}

static void
refuse_exposure(GError     **error,
                const gchar *path,
                const gchar *shown,
                gboolean     passwords)
{
    if (passwords)
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                    "'%s' cannot be mounted: it would expose %s, which "
                    "holds every desktop's VNC password",
                    path, shown);
    else
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                    "'%s' cannot be mounted: it would expose %s, which "
                    "holds the operator socket, the agent sockets or the "
                    "link socket",
                    path, shown);
}

gboolean
clawt_mount_exposes_sockets(const gchar *path,
                            ClawtConfig *config,
                            GError     **error)
{
    g_autofree gchar *canon = NULL;
    g_autofree gchar *display_raw = NULL;
    g_autofree gchar *display_canon = NULL;
    g_autofree gchar *agent_raw = NULL;
    g_autofree gchar *agent_canon = NULL;
    g_auto(GStrv) guards = NULL;
    guint i;

    if (path == NULL || path[0] == '\0')
        return FALSE;

    canon = canonical_mount_path(path);

    if (canon == NULL)
        return FALSE;

    display_raw = display_root_for(config);
    display_canon = canonical_mount_path(display_raw);
    agent_raw = agent_sockets_for(config);
    agent_canon = canonical_mount_path(agent_raw);
    guards = socket_guards(config);

    for (i = 0; guards != NULL && guards[i] != NULL; i++) {
        if (!clawt_path_is_within(guards[i], canon))
            continue;

        refuse_exposure(error, path, guards[i],
                        display_canon != NULL &&
                        g_strcmp0(guards[i], display_canon) == 0);
        return TRUE;
    }

    /*
     * One file under agent-sockets/ is one agent's socket.  A sibling
     * of that directory, such as clients/, is not under it and is left
     * alone.  The guard is the canonical path of
     * <socket-dir>/agent-sockets, worked out on every call, not the
     * basename of wherever that path's symlink lands: a link to
     * alien-socks still refuses every file under the target.  The
     * directory itself and its parents are refused here too, because
     * the guards above may have been canonicalised at daemon start,
     * before agent-sockets was replaced by a link (VENTURE #91).
     */
    if (agent_canon != NULL &&
        (clawt_path_is_within(canon, agent_canon) ||
         clawt_path_is_within(agent_canon, canon))) {
        refuse_exposure(error, path, agent_canon, FALSE);
        return TRUE;
    }

    /*
     * And computer-sockets/, beside it: what a container is given there is
     * the daemon's to place (computer.agent_socket), one agent's in one
     * container.  Written by hand it could be another agent's.
     */
    if (agent_raw != NULL) {
        g_autofree gchar *beside = g_path_get_dirname(agent_raw);
        g_autofree gchar *raw = g_build_filename(beside, "computer-sockets",
                                                 NULL);
        g_autofree gchar *held = canonical_mount_path(raw);

        if (held != NULL &&
            (clawt_path_is_within(canon, held) ||
             clawt_path_is_within(held, canon))) {
            refuse_exposure(error, path, held, FALSE);
            return TRUE;
        }
    }

    /*
     * vncpasswd is a file under the display directory, one per desktop.
     * Anything inside it is a password or the desktop state beside that
     * password, and the directory and its parents hold all of them.
     *
     * All three from display_canon, worked out on every call.  The
     * directory and its parents used to be left to the guards above,
     * which a config-less clawt_mount_validate() takes from daemon start
     * (clawt_mount_use_config_sockets()): a display directory replaced
     * by a symlink afterwards was judged by where it pointed then, so
     * its new target and the target's parent were let through
     * (VENTURE #116, the display half of what #91 fixed for
     * agent-sockets).
     */
    if (display_canon != NULL &&
        (clawt_path_is_within(canon, display_canon) ||
         clawt_path_is_within(display_canon, canon))) {
        refuse_exposure(error, path, display_canon, TRUE);
        return TRUE;
    }

    /*
     * VM console passwords. The display directory above is one set of
     * them; these three are the other. Worked out and canonicalised on
     * every call, not from the guards remembered at daemon start, so a
     * symlink that replaces the directory afterwards is followed
     * (VENTURE #116). The directory itself, a path inside it, and any
     * ancestor are the same refusal, and the message names VNC
     * passwords. A sibling of the directory is none of those.
     */
    {
        g_autofree gchar *vm_raw = vm_vnc_root_raw();
        g_autofree gchar *vm_canon = canonical_mount_path(vm_raw);
        g_autofree gchar *qemu_raw = libvirt_qemu_config_dir_raw();
        g_autofree gchar *qemu_canon = canonical_mount_path(qemu_raw);
        g_autofree gchar *run_raw = libvirt_qemu_runtime_dir_raw();
        g_autofree gchar *run_canon = canonical_mount_path(run_raw);
        const gchar *roots[3];
        guint r;

        roots[0] = vm_canon;
        roots[1] = qemu_canon;
        roots[2] = run_canon;

        for (r = 0; r < G_N_ELEMENTS(roots); r++) {
            if (roots[r] == NULL)
                continue;

            if (!clawt_path_is_within(canon, roots[r]) &&
                !clawt_path_is_within(roots[r], canon))
                continue;

            refuse_exposure(error, path, roots[r], TRUE);
            return TRUE;
        }
    }

    return FALSE;
}

static gboolean
mount_source_is_host_path(ClawtMount *mount)
{
    ClawtMountType type = clawt_mount_get_mount_type(mount);

    return type != CLAWT_MOUNT_VOLUME && type != CLAWT_MOUNT_TMPFS;
}

gboolean
clawt_mount_list_check_sockets(GPtrArray   *mounts,
                               ClawtConfig *config,
                               GError     **error)
{
    guint i;

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);

        if (!mount_source_is_host_path(mount))
            continue;

        if (clawt_mount_exposes_sockets(clawt_mount_get_source(mount),
                                        config, error))
            return FALSE;
    }

    return TRUE;
}

static void
add_socket_warning(GPtrArray   *out,
                   const gchar *key,
                   const gchar *path,
                   ClawtConfig *config)
{
    g_autoptr(GError) why = NULL;

    if (path == NULL || path[0] == '\0')
        return;

    if (!clawt_mount_exposes_sockets(path, config, &why))
        return;

    g_ptr_array_add(out, g_strdup_printf("%s: %s", key, why->message));
}

/*
 * accounts.<id>.config_dir and a connector's token_file reach the box
 * through grant(), which already refuses a socket path (VENTURE #90).
 * Validation has to name the key before anybody builds that box
 * (VENTURE #92). The instance-level token_file is one sentence; a
 * per-agent override that names a different path is its own key, and
 * an inline connector is the agent's.
 */
static void
add_account_and_connector_socket_warnings(GPtrArray   *out,
                                          ClawtConfig *config)
{
    g_autoptr(GPtrArray) accounts = NULL;
    GPtrArray *integrations;
    GPtrArray *agents;
    guint i;

    accounts = clawt_config_get_accounts(config);

    for (i = 0; accounts != NULL && i < accounts->len; i++) {
        ClawtAccountSpec *spec = g_ptr_array_index(accounts, i);
        g_autofree gchar *key = NULL;

        if (spec->id == NULL)
            continue;

        key = g_strdup_printf("accounts.%s.config_dir", spec->id);
        add_socket_warning(out, key, spec->config_dir, config);
    }

    integrations = clawt_config_get_integrations(config);

    for (i = 0; integrations != NULL && i < integrations->len; i++) {
        ClawtIntegrationConfig *instance =
            g_ptr_array_index(integrations, i);
        const gchar *name = clawt_integration_config_get_name(instance);
        const gchar *token;
        g_autofree gchar *key = NULL;

        if (g_strcmp0(clawt_integration_config_get_type_id(instance),
                      "connector") != 0)
            continue;

        token = clawt_integration_config_get_string(instance, NULL,
                                                    "token_file");
        key = g_strdup_printf("integrations.%s.token_file",
                              name != NULL ? name : "");
        add_socket_warning(out, key, token, config);
    }

    agents = clawt_config_get_agents(config);

    /*
     * Not clawt_integration_resolve_for_agent(). That reads every
     * instance's scope, and a misspelt scope warns at the read. The
     * warning is meant for the caller who asked about coverage
     * (g_test_expect_message is armed after load). Asking from here
     * fires it inside clawt_config_load_from_string().
     */
    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(agents, i);
        const gchar *agent_id = clawt_agent_config_get_id(agent);
        g_autofree gchar *inline_key = NULL;
        guint j;

        if (clawt_integration_is_enabled(agent, "connector")) {
            inline_key = g_strdup_printf(
                "agents.%s.integrations.connector.token_file",
                agent_id != NULL ? agent_id : "");
            add_socket_warning(out, inline_key,
                clawt_agent_config_get_string(
                    agent, "integrations.connector.token_file"),
                config);
        }

        for (j = 0; integrations != NULL && j < integrations->len; j++) {
            ClawtIntegrationConfig *instance =
                g_ptr_array_index(integrations, j);
            const gchar *token;
            const gchar *base;
            const gchar *name;
            g_autofree gchar *key = NULL;

            if (g_strcmp0(clawt_integration_config_get_type_id(instance),
                          "connector") != 0)
                continue;

            token = clawt_integration_config_get_string(instance, agent_id,
                                                        "token_file");
            base = clawt_integration_config_get_string(instance, NULL,
                                                       "token_file");

            /* The instance path was already said above. */
            if (g_strcmp0(base, token) == 0)
                continue;

            name = clawt_integration_config_get_name(instance);
            key = g_strdup_printf(
                "integrations.%s.per_agent.%s.token_file",
                name != NULL ? name : "",
                agent_id != NULL ? agent_id : "");
            add_socket_warning(out, key, token, config);
        }
    }
}

/*
 * Defined in clawt-config.c. Not a header symbol: a socket check reads
 * the mount list again, and that second parse must not repeat the
 * scope warning the first read already owes the caller.
 */
void clawt_config_mount_warnings_push(void);
void clawt_config_mount_warnings_pop(void);

gchar **
clawt_mount_socket_exposure_warnings(ClawtConfig *config)
{
    g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) defaults = NULL;
    GPtrArray *agents;
    guint i;
    gchar **result = NULL;

    g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);

    clawt_config_mount_warnings_push();

    defaults = clawt_config_get_default_mounts(config);

    for (i = 0; defaults != NULL && i < defaults->len; i++) {
        ClawtMount *mount = g_ptr_array_index(defaults, i);
        g_autofree gchar *key = g_strdup_printf("defaults.mounts[%u]", i);

        if (!mount_source_is_host_path(mount))
            continue;

        add_socket_warning(out, key, clawt_mount_get_source(mount), config);
    }

    agents = clawt_config_get_agents(config);

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(agents, i);
        const gchar *id = clawt_agent_config_get_id(agent);
        g_autoptr(GPtrArray) mounts = clawt_agent_config_get_mounts(agent);
        g_auto(GStrv) extra = NULL;
        guint j;

        for (j = 0; mounts != NULL && j < mounts->len; j++) {
            ClawtMount *mount = g_ptr_array_index(mounts, j);
            g_autofree gchar *key = g_strdup_printf(
                "agents.%s.computer.mounts[%u]",
                id != NULL ? id : "", j);

            if (!mount_source_is_host_path(mount))
                continue;

            add_socket_warning(out, key, clawt_mount_get_source(mount),
                               config);
        }

        extra = clawt_agent_config_get_string_list(agent,
                                                   "runtime.confine_paths");

        for (j = 0; extra != NULL && extra[j] != NULL; j++) {
            g_autofree gchar *key = g_strdup_printf(
                "agents.%s.runtime.confine_paths[%u]",
                id != NULL ? id : "", j);

            add_socket_warning(out, key, extra[j], config);
        }
    }

    add_account_and_connector_socket_warnings(out, config);

    if (out->len > 0) {
        g_ptr_array_add(out, NULL);
        result = (gchar **)g_ptr_array_free(g_steal_pointer(&out), FALSE);
    }

    clawt_config_mount_warnings_pop();

    return result;
}
