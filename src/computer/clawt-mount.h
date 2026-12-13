/*
 * clawt-mount.h - A host path shared into an agent's computer
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * One mount, described once and translated per backend: bind mounts for a
 * container, virtiofs shares for a VM, and for a host computer the
 * confinement allowlist itself.  Describing it once is the point -- the
 * three backends spell the same idea very differently, and a user should
 * not have to know which.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-enums.h"
#include "clawt-types.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_MOUNT (clawt_mount_get_type())

GType clawt_mount_get_type(void) G_GNUC_CONST;

/**
 * clawt_mount_new:
 * @source: (nullable): host path, or %NULL for tmpfs
 * @target: absolute path inside the computer
 *
 * Returns: (transfer full): a new #ClawtMount
 */
ClawtMount *clawt_mount_new(const gchar *source,
                            const gchar *target);

ClawtMount *clawt_mount_copy(ClawtMount *self);
void        clawt_mount_free(ClawtMount *self);

const gchar    *clawt_mount_get_source(ClawtMount *self);
const gchar    *clawt_mount_get_target(ClawtMount *self);
ClawtMountMode  clawt_mount_get_mode(ClawtMount *self);
ClawtMountType  clawt_mount_get_mount_type(ClawtMount *self);
ClawtRelabel    clawt_mount_get_relabel(ClawtMount *self);
const gchar    *clawt_mount_get_size(ClawtMount *self);
gboolean        clawt_mount_get_create(ClawtMount *self);
gboolean        clawt_mount_get_required(ClawtMount *self);

void clawt_mount_set_mode(ClawtMount *self, ClawtMountMode mode);
void clawt_mount_set_mount_type(ClawtMount *self, ClawtMountType type);
void clawt_mount_set_relabel(ClawtMount *self, ClawtRelabel relabel);
void clawt_mount_set_size(ClawtMount *self, const gchar *size);
void clawt_mount_set_create(ClawtMount *self, gboolean create);
void clawt_mount_set_required(ClawtMount *self, gboolean required);

/**
 * clawt_mount_validate:
 * @self: a #ClawtMount
 * @error: (out) (optional): return location for a #GError
 *
 * Checks one mount in isolation: that the target is absolute, that a
 * non-tmpfs mount has a source, that the source exists or may be created,
 * and that neither path tries to escape through "..".
 *
 * Returns: %TRUE if the mount is usable
 */
gboolean clawt_mount_validate(ClawtMount  *self,
                              GError     **error);

/**
 * clawt_mount_set_forbidden_sources:
 * @paths: (array zero-terminated=1) (nullable): directories no mount may
 *   expose, or %NULL to clear
 *
 * Directories that must never be mounted into any computer.
 *
 * The daemon's state directory holds every agent's link token and
 * resolved credentials, so an agent that could read it could read every
 * other agent's mail and impersonate any of them.  The refusal was
 * documented from the start and simply never implemented; validation
 * checked a mount's shape and never what it pointed at.
 *
 * Set once by the daemon at startup, because a mount is validated in
 * several places and each of them needs the same answer.
 */
void clawt_mount_set_forbidden_sources(const gchar * const *paths);

/**
 * CLAWT_MOUNT_TAG_MAX:
 *
 * How long a virtiofs tag may be, in bytes.
 *
 * qemu's limit, and it refuses the *device* rather than truncating:
 * "tag property must be 36 bytes or less", at which point the domain
 * does not start at all.
 */
#define CLAWT_MOUNT_TAG_MAX (36)

/**
 * clawt_mount_tag:
 * @target: the path the share appears at inside the guest
 *
 * The name the guest mounts the share by.
 *
 * A `<filesystem>` device is addressed by tag, and the tag used to be
 * the target path itself -- which works until the path is 37 bytes.
 * `/mnt/clawtilla/exchange/ubuntu-tester` is, and the domain then fails
 * to start with an error about a property nobody set by hand.
 *
 * Pure, and stable for ever: the tag is written into the guest's fstab
 * at first boot and into the domain XML on every provision, so a tag
 * that changed would leave the guest mounting a device that no longer
 * exists.  Both callers go through here for the same reason -- two
 * spellings of it would differ exactly once and the share would be
 * silently missing.
 *
 * Returns: (transfer full): a tag of at most %CLAWT_MOUNT_TAG_MAX bytes
 */
gchar *clawt_mount_tag(const gchar *target);

/**
 * clawt_mount_resolved_source:
 * @self: a #ClawtMount
 *
 * The source with "~" and XDG variables expanded, and symlinks resolved.
 *
 * Resolved rather than literal because the resolved path is what actually
 * gets mounted, and what has to be checked against the paths an agent must
 * never reach.
 *
 * Returns: (transfer full) (nullable): the real path, or %NULL
 */
gchar *clawt_mount_resolved_source(ClawtMount *self);

/**
 * clawt_mount_resolve_path:
 * @source: (nullable): a mount source as written
 *
 * clawt_mount_resolved_source() for a bare path, with no mount to hold:
 * safe on any thread, so an agent start can resolve its computer's mount
 * sources on a worker before the computer is described.
 *
 * Returns: (transfer full) (nullable): the real path, the expanded one
 *   when it cannot be resolved, or %NULL for %NULL
 */
gchar *clawt_mount_resolve_path(const gchar *source);

/**
 * clawt_mount_relabel_refusal:
 * @self: a #ClawtMount
 *
 * Says why this mount's SELinux relabel cannot work, or agrees that it
 * can.
 *
 * A `relabel` makes podman walk every file under the source at container
 * start, and an unprivileged daemon cannot change the label of a file it
 * does not own.  So a mount of a system directory fails the whole start
 * with libpod's bare `lsetxattr ... operation not permitted` -- an HTTP
 * 500 that names a container id and a syscall, not the mount or the fix.
 * A crash-analysis agent given `/var/lib/systemd/coredump` never started,
 * and the toast cut the message exactly where the reason began.
 *
 * Checked here, before anything is provisioned, so the refusal can name
 * the mount and the one-line remedy.  It looks at the owner of the source
 * itself: a foreign-owned file deeper inside an otherwise-owned tree is
 * still podman's to report, because only the walk finds it.
 *
 * Returns: (transfer full) (nullable): the refusal, or %NULL when the
 * relabel can proceed or there is nothing to check
 */
gchar *clawt_mount_relabel_refusal(ClawtMount *self);

/**
 * clawt_mount_list_check_relabel:
 * @mounts: (element-type ClawtMount) (nullable): the mounts a computer
 *   is about to be provisioned with
 * @error: return location for a #GError
 *
 * clawt_mount_relabel_refusal() over a whole mount list, stopping at the
 * first refusal.  One implementation, because the container and distrobox
 * backends both apply relabel options and two copies of this walk would
 * differ exactly once.
 *
 * Returns: %TRUE when every relabel can proceed
 */
gboolean clawt_mount_list_check_relabel(GPtrArray *mounts, GError **error);

/**
 * clawt_mount_get_scope:
 * @self: a #ClawtMount
 *
 * Who this mount is for, when it is one of the fleet's shared folders.
 *
 * %CLAWT_SCOPE_ALL unless the entry said otherwise, because a folder
 * put in `defaults.mounts` is by definition a default -- and a mount an
 * agent declared for itself is already agent-scoped, so this is
 * meaningless there and left at ALL.
 *
 * Returns: the scope
 */
ClawtScope clawt_mount_get_scope(ClawtMount *self);

/**
 * clawt_mount_set_scope:
 * @self: a #ClawtMount
 * @scope: a #ClawtScope
 */
void clawt_mount_set_scope(ClawtMount *self, ClawtScope scope);

/**
 * clawt_mount_get_agents:
 * @self: a #ClawtMount
 *
 * The agent ids named by a `selected` scope.
 *
 * Returns: (transfer none) (nullable) (array zero-terminated=1): the ids
 */
const gchar * const *clawt_mount_get_agents(ClawtMount *self);

/**
 * clawt_mount_set_agents:
 * @self: a #ClawtMount
 * @agents: (nullable) (array zero-terminated=1): agent ids
 */
void clawt_mount_set_agents(ClawtMount *self, const gchar * const *agents);

/**
 * clawt_mount_get_teams:
 * @self: a #ClawtMount
 *
 * The team ids named by a `selected` scope.
 *
 * Naming a team is how a shared folder covers a group without being
 * rewritten every time somebody joins it, which is the whole reason
 * teams exist.
 *
 * Returns: (transfer none) (nullable) (array zero-terminated=1): the ids
 */
const gchar * const *clawt_mount_get_teams(ClawtMount *self);

/**
 * clawt_mount_set_teams:
 * @self: a #ClawtMount
 * @teams: (nullable) (array zero-terminated=1): team ids
 */
void clawt_mount_set_teams(ClawtMount *self, const gchar * const *teams);

/**
 * clawt_mount_covers:
 * @self: a #ClawtMount
 * @agent_id: the agent being asked about
 * @team: (nullable): the team that agent is on
 *
 * Whether this shared folder applies to that agent.
 *
 * Goes through clawt_scope_covers(), the same rule integrations use --
 * so "who gets this" has one answer in the tree rather than two that
 * differ on the case nobody tested.
 *
 * Returns: %TRUE if it applies
 */
gboolean clawt_mount_covers(ClawtMount  *self,
                            const gchar *agent_id,
                            const gchar *team);

/**
 * clawt_mount_validate_fleet:
 * @config: the fleet's configuration
 * @warnings: (out) (optional) (array zero-terminated=1): what is wrong,
 *   or %NULL when nothing is
 *
 * What only the whole fleet can see about `defaults.mounts`: an entry
 * scoped to agents or teams that do not exist, and an entry that
 * therefore reaches nobody.
 *
 * `agents:` and `teams:` are two lists, and an id in the wrong one
 * matches nothing -- deliberately, since an agent removed for the
 * afternoon must not stop the fleet starting. That silence is fine for
 * the case it was written for and wrong for the case that actually
 * happens: a team id written under `agents:` shares the folder with
 * nobody, the agents that were meant to get it start perfectly, and the
 * only symptom is a code reviewer with no code.
 *
 * Reported rather than enforced, like the team rules -- a fleet is
 * edited by hand and half-built states are ordinary. Every warning
 * names the entry by its target and says which list to move the id to,
 * because the fix is one word and the diagnosis is the whole cost.
 *
 * Whether an id matches goes through the same reasoning
 * clawt_mount_covers() applies, so a warning cannot contradict what the
 * daemon then does: a team is one that is declared *or* one an agent
 * names, since that is what the rule matches on.
 *
 * Returns: %TRUE when there is nothing to say
 */
gboolean clawt_mount_validate_fleet(ClawtConfig *config, GStrv *warnings);

/**
 * clawt_mount_sort_scope:
 * @config: the fleet's configuration
 * @who: (nullable) (array zero-terminated=1): names, each of which is an
 *   agent id or a team id
 * @out_agents: (out) (optional) (array zero-terminated=1): the agent ids
 * @out_teams: (out) (optional) (array zero-terminated=1): the team ids
 *
 * Sorts one list of names into the two lists `defaults.mounts` keeps.
 *
 * Here, and not in a client, because it is the same question
 * clawt_mount_covers() answers and the two must agree. A client asking
 * `team.list` gets the teams somebody *declared* -- and an agent can be
 * on a team nobody declared, which the sidebar already draws and the
 * context menu already offers. So the GTK folder dialog, whose one field
 * says "teams or agents", filed every such name under `agents:`, where
 * it matched nothing: the folder reached nobody, the agents that were
 * meant to have it started perfectly, and the warning that eventually
 * said so contradicted the control that had caused it.
 *
 * A team is one that is declared *or* one an agent names, because that
 * is what clawt_mount_covers() matches on. A name that is neither an
 * agent nor a team goes to @out_agents, where
 * clawt_mount_validate_fleet() will say so -- guessing "team" for an
 * unknown name would silently widen a folder to a group somebody may be
 * about to create.
 *
 * A name that is both an agent id and a team id is taken as the agent,
 * matching the order clawt_scope_covers() checks in.
 */
void clawt_mount_sort_scope(ClawtConfig          *config,
                            const gchar * const  *who,
                            GStrv                *out_agents,
                            GStrv                *out_teams);

/**
 * clawt_mount_merge_defaults:
 * @defaults: (element-type ClawtMount) (nullable): the fleet's shared
 *   folders, already filtered to the ones covering this agent
 * @own: (element-type ClawtMount) (nullable): what this agent declared
 *
 * The mounts an agent actually gets, with its own winning.
 *
 * A default that an agent has overridden by target must not also be
 * applied, or the two would both be mounted at one path -- which
 * validation refuses, so an agent that customised one shared folder
 * would stop starting entirely. Keyed on the target because the target
 * is what has to be unique; two sources cannot occupy one path inside
 * the computer.
 *
 * Defaults come first so the order in the rendered config reads
 * fleet-then-agent, which is the order somebody debugging one would
 * expect to find them in.
 *
 * A pure function, so the override rule can be asserted without a
 * container: the failure it prevents is an agent that will not start,
 * and reproducing that needs podman.
 *
 * Returns: (transfer full) (element-type ClawtMount): the effective
 *   list, holding copies
 */
GPtrArray *clawt_mount_merge_defaults(GPtrArray *defaults, GPtrArray *own);

/**
 * clawt_mount_use_config_sockets:
 * @config: (nullable): the running fleet configuration, or %NULL to clear
 *
 * Remembers where this daemon's sockets live, and the display
 * directory, for checks that have a mount list and no #ClawtConfig.
 * The daemon sets it once state_dir is known. %NULL clears it; a check
 * with no config and nothing remembered uses the default socket
 * locations and the default display directory.
 */
void clawt_mount_use_config_sockets(ClawtConfig *config);

/**
 * clawt_mount_exposes_sockets:
 * @path: a host path an operator asked to mount or bind
 * @config: (nullable): the fleet configuration, or %NULL
 * @error: (out) (optional): return location for a #GError
 *
 * Whether @path is, or contains, the operator socket's directory, the
 * agent-sockets directory, the link socket's directory, one of those
 * socket files, the display directory, the VM state directory,
 * libvirt's session qemu directory, or its runtime qemu directory.
 *
 * The display directory is the parent of clawt_config_display_dir()
 * (`<daemon.state_dir>/displays`). Each desktop's VNC password is a
 * file under it. A mount of that directory, of any ancestor of it, or
 * of a path inside it is refused. The path is taken from that helper,
 * not from a fixed string.
 *
 * The VM state directory is `g_get_user_data_dir()/clawtilla/vms`, the
 * directory vnc_password_path() builds each guest's `vnc-password`
 * file under. libvirt's session qemu directory is where
 * `qemu:///session` writes the domain XML, `passwd=` included:
 * `$XDG_CONFIG_HOME/libvirt/qemu` when that variable is an absolute
 * path, and `g_get_user_config_dir()/libvirt/qemu` otherwise. Its
 * runtime qemu directory holds each running domain's status XML,
 * `passwd=` included: `$XDG_RUNTIME_DIR/libvirt/qemu` when that
 * variable is an absolute path, and
 * `g_get_user_runtime_dir()/libvirt/qemu` otherwise. A mount of any of
 * these three directories, of any ancestor of one, or of a path inside
 * one is refused, and the error names VNC passwords. All are
 * canonicalised on every call, not remembered at daemon start. A
 * sibling of one is not a match. None of the paths is read from
 * @config.
 *
 * The path is canonicalised first: realpath() where something exists,
 * the missing tail reattached, then `.` and `..` and trailing slashes
 * collapsed. A symlink is followed. A sibling of the socket directory,
 * and a directory under it that does not hold the sockets, is not a
 * match. A path inside `agent-sockets/` is: every name there is an
 * agent socket. That directory is the canonical path of
 * `<socket-dir>/agent-sockets`, so a symlink to a directory with a
 * different basename still refuses every file under the target.
 *
 * @config %NULL uses the directories remembered by
 * clawt_mount_use_config_sockets(), or the default locations when none
 * have been remembered. The default runtime directory is taken from
 * the `XDG_RUNTIME_DIR` environment variable when that is set. The
 * default display directory is `~/.clawtilla/displays`, which is what
 * clawt_config_display_dir() returns when `daemon.state_dir` is unset
 * or @config is %NULL. The factory's no-fleet display computer uses
 * that same call.
 *
 * Returns: %TRUE when the path must be refused. The error is set.
 */
gboolean clawt_mount_exposes_sockets(const gchar *path,
                                     ClawtConfig *config,
                                     GError     **error);

/**
 * clawt_mount_list_check_sockets:
 * @mounts: (element-type ClawtMount) (nullable): mounts about to be applied
 * @config: (nullable): the fleet configuration, or %NULL
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_mount_exposes_sockets() over a mount list. A volume or a tmpfs
 * has no host path and is skipped. Stops at the first refusal.
 *
 * Returns: %TRUE when none of the mounts would expose a socket
 */
gboolean clawt_mount_list_check_sockets(GPtrArray   *mounts,
                                        ClawtConfig *config,
                                        GError     **error);

/**
 * clawt_mount_socket_exposure_warnings:
 * @config: the fleet configuration
 *
 * One sentence per mount, runtime.confine_paths entry,
 * accounts.<id>.config_dir or connector token_file that would expose
 * the daemon's sockets. Each sentence starts with the key:
 * `defaults.mounts[N]`, `agents.<id>.computer.mounts[N]`,
 * `agents.<id>.runtime.confine_paths[N]`, `accounts.<id>.config_dir`,
 * `integrations.<name>.token_file`,
 * `integrations.<name>.per_agent.<agent>.token_file` or
 * `agents.<id>.integrations.connector.token_file`. There is no
 * team-level mounts key.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): the
 *   sentences, or %NULL when there is nothing to say
 */
gchar **clawt_mount_socket_exposure_warnings(ClawtConfig *config);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtMount, clawt_mount_free)

G_END_DECLS
