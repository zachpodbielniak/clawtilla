/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif
#include <glib.h>
G_BEGIN_DECLS
/**
 * clawt_backup_create:
 * @state_dir: quiescent daemon state directory
 * @archive: new archive filename
 * @error: return location for an error
 *
 * Holds daemon.lock throughout the snapshot. Includes fleet config.yaml; excludes agents/ID/config.yaml,
 * credentials, tokens, sessions, .git, .env, .ssh, .mcp.json and nonregular files. Archives are
 * bounded to 256 MiB; files are bounded to 64 MiB. Never overwrites an archive.
 * Returns: whether the archive was created
 */
gboolean clawt_backup_create(const gchar *state_dir, const gchar *archive, GError **error);
/**
 * clawt_backup_create_full:
 * @state_dir: fleet state directory
 * @archive: archive filename to create
 * @out_links: (out) (optional) (array zero-terminated=1) (transfer full):
 *   the links left out, as paths under @state_dir: an agent that
 *   `agent import --link` made one, and every link in an agent's directory;
 *   empty when there were none
 * @error: (out) (optional): return location for an error
 *
 * clawt_backup_create(), saying what is not in the archive.  A link under
 * agents/ -- the ones clawtilla makes to an agent's skills, and whatever
 * the agent made itself -- is left out, and where it leads is never read.
 * A link anywhere else refuses the backup.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_backup_create_full(const gchar *state_dir, const gchar *archive,
	gchar ***out_links, GError **error);

/**
 * clawt_backup_create_report:
 * @state_dir: fleet state directory
 * @archive: archive filename to create
 * @out_links: (out) (optional) (array zero-terminated=1) (transfer full):
 *   as for clawt_backup_create_full()
 * @out_deep: (out) (optional) (array zero-terminated=1) (transfer full):
 *   what was left out because it is nested more than 64 levels deep, or
 *   has a path of more than 4096 bytes, as paths under @state_dir
 * @error: (out) (optional): return location for an error
 *
 * clawt_backup_create_full(), saying also what was too deep.  That is left
 * out only under agents/ and rehearsals/, whose contents are an agent's
 * own; anywhere else it refuses the backup.  The names are as an agent
 * chose them: escape them before they are shown.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.106.0
 */
gboolean clawt_backup_create_report(const gchar *state_dir,
	const gchar *archive, gchar ***out_links, gchar ***out_deep,
	GError **error);

/**
 * clawt_backup_restore:
 * @archive: archive filename
 * @destination: (nullable): new directory, or NULL for verification only
 * @error: (out) (optional): return location for an error
 *
 * Validates the complete manifest and SHA256 checksums before creating a private
 * destination. Existing destinations are rejected. Returns a path manifest for
 * preview, or the restored manifest. An I/O failure may leave a partial destination.
 * Returns: (transfer full) (nullable): newline separated paths, or NULL on failure
 */
gchar *clawt_backup_restore(const gchar *archive, const gchar *destination, GError **error);
G_END_DECLS
