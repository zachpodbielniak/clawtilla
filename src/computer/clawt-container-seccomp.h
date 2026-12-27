/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * clawt-container-seccomp.h - The system calls an agent's container may make
 *
 * podman's own filter with the kernel's keyrings taken out (VENTURE #1070).
 * On a host without SELinux a program in a container could read a key of
 * the daemon's user by its number: keys are not in any namespace a
 * container is given, and podman lets keyctl() through.
 */

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#ifndef CLAWT_CONTAINER_SECCOMP_H
#define CLAWT_CONTAINER_SECCOMP_H

#include <glib.h>

G_BEGIN_DECLS

/**
 * clawt_container_seccomp_without_keys:
 * @profile: a seccomp profile, in the JSON podman reads
 * @error: return location for an error
 *
 * Takes keyctl, add_key and request_key out of every rule of @profile, so
 * that its default action answers them.  A rule left with no names goes.
 *
 * Returns: (transfer full) (nullable): the profile without them, or %NULL
 *   when @profile is not one, or allows by default (taking a name out of
 *   such a profile would let the call through)
 *
 * Since: 0.110.4
 */
gchar *clawt_container_seccomp_without_keys(const gchar  *profile,
                                            GError      **error);

/**
 * clawt_container_seccomp_is_operators:
 * @config_dirs: (array zero-terminated=1): the directories that hold a
 *   containers.conf
 *
 * Whether somebody named a profile of their own (`seccomp_profile` in a
 * containers.conf or a file of its containers.conf.d), which is theirs to
 * keep.
 *
 * Returns: %TRUE when one is named
 *
 * Since: 0.110.4
 */
gboolean clawt_container_seccomp_is_operators(const gchar *const *config_dirs);

/**
 * clawt_container_seccomp_write:
 * @path: where to write the profile
 * @error: return location for an error
 *
 * Writes this machine's podman profile without the keyrings to @path.
 *
 * Returns: %TRUE when @path has it.  %FALSE with @error unset when there is
 *   nothing to write one from -- podman uses the operator's, or has none on
 *   disk -- and the container is made with podman's own choice
 *
 * Since: 0.110.4
 */
gboolean clawt_container_seccomp_write(const gchar  *path,
                                       GError      **error);

G_END_DECLS

#endif /* CLAWT_CONTAINER_SECCOMP_H */
