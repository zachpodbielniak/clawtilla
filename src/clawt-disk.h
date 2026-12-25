/*
 * clawt-disk.h - How much disk a directory holds, and aging out scratch
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #430: the agents' checkouts and their containers' /tmp grew to
 * hundreds of gigabytes, and the one size tool that could have said so
 * (`podman system df`) failed on a single file name that was not valid
 * UTF-8.  Everything here works on raw bytes -- a name is never decoded,
 * only escaped when it is logged -- and skips and counts what it cannot
 * read rather than failing the whole walk.
 *
 * All of it blocks on the file system.  Call it from a worker, never
 * from the daemon's main context.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * clawt_disk_usage:
 * @path: a file or directory
 * @out_skipped: (out) (optional): how many entries could not be read
 *
 * The space @path takes on disk -- allocated blocks, not apparent
 * sizes -- counting a file with several links once per call, never
 * following a symlink and never crossing into another file system.  An
 * entry that cannot be read (permissions, a vanished file) is skipped,
 * counted in @out_skipped and logged at debug level with its name
 * escaped.  Since 0.106.0 a tree is measured 64 levels down and for the
 * first million entries; what is below or beyond that is not counted, and
 * @out_skipped says so.
 *
 * Blocking.
 *
 * Returns: the bytes, 0 for a path that does not exist
 *
 * Since: 0.89.0
 */
guint64 clawt_disk_usage(const gchar *path, guint *out_skipped);

/**
 * clawt_disk_newest_mtime:
 * @path: a file or directory
 * @stop_after: give up once something newer than this is found (seconds
 *   since the epoch); 0 never gives up
 *
 * The newest modification time of anything at or beneath @path, in
 * seconds since the epoch, without following symlinks.  Entries that
 * cannot be read are skipped, so the answer is a lower bound.  The walk
 * stops early at the first entry newer than @stop_after, and since
 * 0.106.0 goes no further than 64 levels down and a million entries.
 *
 * Blocking.
 *
 * Returns: the newest mtime found, 0 when @path cannot be read at all
 *
 * Since: 0.89.0
 */
gint64 clawt_disk_newest_mtime(const gchar *path, gint64 stop_after);

/**
 * clawt_disk_age_out:
 * @dir: the scratch directory, e.g. an agent's /tmp on the host
 * @cutoff: seconds since the epoch; a top-level entry with nothing at or
 *   beneath it modified after this is removed
 * @out_freed: (out) (optional): bytes the removed entries held
 * @out_removed: (out) (optional): how many top-level entries went
 * @out_skipped: (out) (optional): entries that could not be read or
 *   removed, each logged
 *
 * Ages out @dir's top-level entries, the way the ticket's stopgap did by
 * hand: an entry goes only when nothing inside it has been touched since
 * @cutoff, so a build somebody is in the middle of is never taken.
 * Everything is done from a descriptor of @dir, so nothing outside it is
 * reached whatever is renamed or linked there meanwhile: a symlink is
 * unlinked rather than followed, a @dir that is one is not entered at
 * all, and @dir itself stays.  An entry that cannot be read or
 * removed -- a name that is not valid UTF-8 included -- is skipped and
 * logged, never a reason to stop.
 *
 * Blocking.
 *
 * Returns: %FALSE only when @dir itself is a link or cannot be opened
 *
 * Since: 0.89.0
 */
gboolean clawt_disk_age_out(const gchar *dir,
                            gint64       cutoff,
                            guint64     *out_freed,
                            guint       *out_removed,
                            guint       *out_skipped);

/**
 * clawt_disk_format_mib:
 * @bytes: a size
 *
 * Returns: (transfer full): @bytes as "N MiB", rounded to the nearest
 *   mebibyte, or "N.N GiB" past a gibibyte
 *
 * Since: 0.89.0
 */
gchar *clawt_disk_format_mib(guint64 bytes);

/**
 * clawt_disk_guest_age_out_argv:
 * @cutoff_minutes: how many minutes ago counts as "not touched since"
 *
 * The argv that ages out /tmp inside a container or VM that clawtilla
 * cannot reach from the host -- an older container with no /tmp mount,
 * a VM -- run through the computer's own exec (`podman exec`, ssh).  A
 * POSIX `sh -c` script: each top-level entry of /tmp with nothing in it
 * modified in the last @cutoff_minutes is removed (the X11 and ICE
 * socket directories never are), and one line `freed <KiB> <count>
 * <failed>` is printed at the end.  Names are never decoded, so one that
 * is not valid UTF-8 is handled like any other.
 *
 * Returns: (transfer full): the argv
 *
 * Since: 0.89.0
 */
GStrv clawt_disk_guest_age_out_argv(gint64 cutoff_minutes);

/**
 * clawt_disk_parse_guest_age_out:
 * @output: (nullable): what the script printed
 * @out_freed: (out) (optional): the bytes it freed
 * @out_removed: (out) (optional): how many entries it removed
 * @out_failed: (out) (optional): how many it could not remove
 *
 * Reads the summary line clawt_disk_guest_age_out_argv() prints.
 *
 * Returns: %TRUE when the line was there
 *
 * Since: 0.89.0
 */
gboolean clawt_disk_parse_guest_age_out(const gchar *output,
                                        guint64     *out_freed,
                                        guint       *out_removed,
                                        guint       *out_failed);

/**
 * CLAWT_DISK_GUEST_DU_ARGV:
 *
 * The command that measures /tmp inside a machine: `du -skx /tmp`,
 * whose first field is KiB.  du reads names as bytes, so an undecodable
 * one is counted like the rest.
 */
#define CLAWT_DISK_GUEST_DU_ARGV { "du", "-skx", "/tmp", NULL }

G_END_DECLS
