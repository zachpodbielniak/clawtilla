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
 *   as clawt_backup_create_full() returns them
 * @out_credentials: (out) (optional) (array zero-terminated=1) (transfer full):
 *   what was left out for holding credentials, as paths under @state_dir;
 *   a directory stands for everything in it
 * @error: (out) (optional): return location for an error
 *
 * clawt_backup_create_full(), also saying which of
 * clawt_backup_credential_paths() the state directory had.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_backup_create_report(const gchar *state_dir, const gchar *archive,
	gchar ***out_links, gchar ***out_credentials, GError **error);

/**
 * clawt_backup_credential_paths:
 *
 * Where, under a state directory, a credential is kept in a place whose
 * name does not say so.  A backup leaves these out and the state
 * directory's .gitignore lists them.  In a component `*` is any run of
 * characters.
 *
 * Returns: (transfer full) (array zero-terminated=1): the paths
 */
gchar **clawt_backup_credential_paths(void);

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
