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
 * @out_left_out: (out) (optional) (array zero-terminated=1) (transfer full):
 *   everything else left out on purpose, as paths under @state_dir; a
 *   directory stands for everything in it
 * @out_deep: (out) (optional) (array zero-terminated=1) (transfer full):
 *   what was left out because it is nested more than 64 levels deep, or
 *   has a path of more than 4096 bytes, as paths under @state_dir
 * @error: (out) (optional): return location for an error
 *
 * clawt_backup_create_full(), also saying what it left out: credentials,
 * sessions, what is made again, and what was too deep.  The last is left
 * out only under agents/ and rehearsals/, whose contents are an agent's
 * own; anywhere else it refuses the backup.  The archive holds both lists,
 * for clawt_backup_restore_report().  The names are as an agent chose them:
 * escape them before they are shown.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.106.0
 */
gboolean clawt_backup_create_report(const gchar *state_dir, const gchar *archive,
	gchar ***out_links, gchar ***out_left_out, gchar ***out_deep,
	GError **error);

/**
 * clawt_backup_git_patterns:
 *
 * Where, under a state directory, a credential is kept, or a copy of one:
 * what its .gitignore lists.  A path from the top, or after `**` and a
 * slash a name at any depth.  In a component `*` is any run of characters.
 *
 * Returns: (transfer full) (array zero-terminated=1): the patterns
 */
gchar **clawt_backup_git_patterns(void);

/**
 * clawt_backup_to_have_again:
 * @path: a path clawt_backup_create_report() said was left out
 *
 * Returns: (nullable): what it was and how to have it again after a
 *   restore, or %NULL when there is nothing to do
 */
const gchar *clawt_backup_to_have_again(const gchar *path);

/**
 * clawt_backup_all_to_have_again:
 *
 * Returns: (transfer full) (array zero-terminated=1): every answer
 *   clawt_backup_to_have_again() has, for an archive that does not say what
 *   it left out
 */
gchar **clawt_backup_all_to_have_again(void);

/**
 * clawt_backup_restore_report:
 * @archive: archive filename
 * @destination: (nullable): new directory, or %NULL for verification only
 * @out_left_out: (out) (optional) (nullable) (array zero-terminated=1) (transfer full):
 *   what the backup left out, as clawt_backup_create_report() returned it;
 *   %NULL when the archive was made before 0.106.0 and does not say
 * @error: (out) (optional): return location for an error
 *
 * clawt_backup_restore(), also saying what the archive does not have.
 *
 * Returns: (transfer full) (nullable): newline separated paths, or %NULL
 */
gchar *clawt_backup_restore_report(const gchar *archive, const gchar *destination,
	gchar ***out_left_out, GError **error);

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
