/*
 * clawt-beneath.h - Files in a directory somebody else can write
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent's workspace and its state directory are bound read-write into
 * its box, and the daemon works on files in both from outside it.  Every
 * name in there is therefore the agent's to choose: a file may have
 * become a link, a FIFO, a device, or something with no end.  The
 * daemon's ordinary file calls took each of those at its word, with the
 * rights of the user who runs the fleet (VENTURE #1021).
 *
 * These are the only calls for a file in such a directory.  They take the
 * directory -- @root, which the configuration or the daemon named, and
 * which may itself be a link -- and a path at or below it, and:
 *
 *  - no component below @root is followed when it is a link;
 *  - nothing waits: a FIFO or a device is opened without blocking and
 *    then refused, as is anything that is not a regular file;
 *  - a file with a second name (a hard link) is refused;
 *  - a read has a bound, checked before anything is allocated and again
 *    while reading;
 *  - a write is a new file renamed into place inside the directory that
 *    was opened, so it replaces a name and never writes through one.
 *
 * @follow turns the rules about links off, and only those, for an agent
 * nothing confines: it can read and write what the daemon can, a link it
 * makes gains it nothing, and an operator's own link -- a persona file
 * kept in a dotfiles repository -- goes on working.  Ask
 * clawt_agent_config_follows_links() for it; never decide it at a call.
 *
 * A path that is refused is %CLAWT_ERROR_CONFINEMENT, naming the entry
 * and what it is; one that is not there is %G_IO_ERROR_NOT_FOUND.
 *
 * All of these block on the file system.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_BENEATH_TEXT_MAX:
 *
 * The most the daemon reads of a text file an agent can write: a persona
 * file, a `.mcp.json`, a token.  Far past what any of them can be and
 * still work -- one identity file larger than 128 KiB already stops its
 * agent from starting.
 */
#define CLAWT_BENEATH_TEXT_MAX (8 * 1024 * 1024)

/**
 * clawt_beneath_open_dir:
 * @root: the directory the path is below
 * @path: (nullable): a directory at or below @root, absolute or relative
 *   to it; %NULL is @root itself
 * @follow: whether links below @root may be followed
 * @error: (out) (optional): return location for a #GError
 *
 * A descriptor for the directory @path.
 *
 * Returns: the descriptor, to be closed, or -1 with @error set
 *
 * Since: 0.105.0
 */
gint clawt_beneath_open_dir(const gchar  *root,
                            const gchar  *path,
                            gboolean      follow,
                            GError      **error);

/**
 * clawt_beneath_open:
 * @root: the directory the path is below
 * @path: a file below @root, absolute or relative to it
 * @follow: whether links below @root may be followed
 * @out_size: (out) (optional): how large it is now
 * @error: (out) (optional): return location for a #GError
 *
 * Opens the regular file @path for reading.
 *
 * Returns: the descriptor, to be closed, or -1 with @error set
 *
 * Since: 0.105.0
 */
gint clawt_beneath_open(const gchar  *root,
                        const gchar  *path,
                        gboolean      follow,
                        gint64       *out_size,
                        GError      **error);

/**
 * clawt_beneath_read:
 * @root: the directory the path is below
 * @path: a file below @root, absolute or relative to it
 * @follow: whether links below @root may be followed
 * @max_bytes: the largest file to read
 * @contents: (out) (transfer full) (array length=length) (element-type guint8):
 *   the bytes, with a NUL after them that @length does not count
 * @length: (out) (optional): how many bytes
 * @error: (out) (optional): return location for a #GError
 *
 * Reads the regular file @path whole.
 *
 * Returns: %TRUE if it was read
 *
 * Since: 0.105.0
 */
gboolean clawt_beneath_read(const gchar  *root,
                            const gchar  *path,
                            gboolean      follow,
                            gsize         max_bytes,
                            gchar       **contents,
                            gsize        *length,
                            GError      **error);

/**
 * clawt_beneath_read_named:
 * @root: (nullable): the directory an agent can write
 * @path: an absolute path somebody named, below @root or not
 * @follow: whether links below @root may be followed
 * @max_bytes: the largest file to read
 * @contents: (out) (transfer full) (array length=length) (element-type guint8):
 *   the bytes, with a NUL after them that @length does not count
 * @length: (out) (optional): how many bytes
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_beneath_read() for a path that need not be in @root, as an
 * agent's picture need not be: one that goes through @root, however it
 * is spelled, is read by @root's rules, and any other is the operator's
 * own file, followed, but still a regular one within @max_bytes.
 *
 * Returns: %TRUE if it was read
 *
 * Since: 0.105.0
 */
gboolean clawt_beneath_read_named(const gchar  *root,
                                  const gchar  *path,
                                  gboolean      follow,
                                  gsize         max_bytes,
                                  gchar       **contents,
                                  gsize        *length,
                                  GError      **error);

/**
 * clawt_beneath_exists:
 * @root: the directory the path is below
 * @path: a path below @root, absolute or relative to it
 * @follow: whether links below @root may be followed
 *
 * Whether anything has the name @path.  Without @follow a link has it,
 * wherever it leads; with @follow it is what the link leads to that
 * counts.
 *
 * Returns: %TRUE if something is there
 *
 * Since: 0.105.0
 */
gboolean clawt_beneath_exists(const gchar *root,
                              const gchar *path,
                              gboolean     follow);

/**
 * clawt_beneath_mkdir:
 * @root: the directory the path is below, which exists
 * @path: the directory to make, absolute or relative to @root
 * @follow: whether links below @root may be followed
 * @mode: its mode, set whether or not it was there
 * @error: (out) (optional): return location for a #GError
 *
 * Makes @path and whatever is missing above it.
 *
 * Returns: %TRUE if it is a directory now
 *
 * Since: 0.105.0
 */
gboolean clawt_beneath_mkdir(const gchar  *root,
                             const gchar  *path,
                             gboolean      follow,
                             gint          mode,
                             GError      **error);

/**
 * clawt_beneath_write:
 * @root: the directory the path is below
 * @path: the file to write, absolute or relative to @root
 * @follow: whether links in the directories below @root may be followed
 * @contents: (array length=length) (element-type guint8): the bytes
 * @length: how many, or -1 for a NUL-terminated string
 * @mode: the file's mode
 * @error: (out) (optional): return location for a #GError
 *
 * Writes @path as a new file renamed into place.  Whatever had the name
 * -- a file, a link, a FIFO -- is replaced and never written through,
 * with or without @follow.
 *
 * Returns: %TRUE if it was written
 *
 * Since: 0.105.0
 */
gboolean clawt_beneath_write(const gchar  *root,
                             const gchar  *path,
                             gboolean      follow,
                             const gchar  *contents,
                             gssize        length,
                             gint          mode,
                             GError      **error);

/**
 * clawt_beneath_write_new:
 * @root: the directory the path is below
 * @path: the file to create, absolute or relative to @root
 * @follow: whether links in the directories below @root may be followed
 * @contents: (array length=length) (element-type guint8): the bytes
 * @length: how many, or -1 when @contents is a string
 * @mode: the file's mode
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_beneath_write() for a name that must be free: %G_IO_ERROR_EXISTS
 * when anything has it, a link included, and that is left as it is.
 *
 * Returns: %TRUE if it was written
 *
 * Since: 0.106.0
 */
gboolean clawt_beneath_write_new(const gchar  *root,
                                 const gchar  *path,
                                 gboolean      follow,
                                 const gchar  *contents,
                                 gssize        length,
                                 gint          mode,
                                 GError      **error);

/**
 * clawt_beneath_write_if_unchanged:
 * @root: the directory the path is below
 * @path: the file to write, absolute or relative to @root
 * @follow: whether links below @root may be followed
 * @expected: (nullable): the text it held when it was read, or %NULL if
 *   it was not there
 * @contents: the new text
 * @mode: the file's mode
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_replace_file_if_unchanged() for a file somebody else can write:
 * replaced only while it still holds @expected, created only while
 * nothing has the name.  %G_IO_ERROR_WRONG_ETAG or %G_IO_ERROR_EXISTS
 * when it changed or appeared, and it is left as it is.
 *
 * Returns: %TRUE if it was written
 *
 * Since: 0.105.0
 */
gboolean clawt_beneath_write_if_unchanged(const gchar  *root,
                                          const gchar  *path,
                                          gboolean      follow,
                                          const gchar  *expected,
                                          const gchar  *contents,
                                          gint          mode,
                                          GError      **error);

/**
 * clawt_beneath_remove:
 * @root: the directory the path is below
 * @path: the name to remove, absolute or relative to @root
 * @follow: whether links in the directories below @root may be followed
 * @error: (out) (optional): return location for a #GError
 *
 * Removes the name @path: a file, or a link itself, never a directory.
 * A name that is not there is success.
 *
 * Returns: %TRUE if nothing has the name now
 *
 * Since: 0.105.0
 */
gboolean clawt_beneath_remove(const gchar  *root,
                              const gchar  *path,
                              gboolean      follow,
                              GError      **error);

/**
 * clawt_beneath_rename:
 * @root: the directory both are below
 * @from: the name now, absolute or relative to @root
 * @to: the name to give it, absolute or relative to @root
 * @follow: whether links in the directories below @root may be followed
 * @error: (out) (optional): return location for a #GError
 *
 * Renames an entry below @root; a link is renamed itself.
 *
 * Returns: %TRUE if it has the new name
 *
 * Since: 0.105.0
 */
gboolean clawt_beneath_rename(const gchar  *root,
                              const gchar  *from,
                              const gchar  *to,
                              gboolean      follow,
                              GError      **error);

/**
 * clawt_beneath_remove_at:
 * @dir: a descriptor for the directory @name is in, which stays open
 * @name: one name in it, as readdir() gives it
 * @shown: how to call it in an error
 * @error: (out) (optional): return location for a #GError
 *
 * Removes @name and everything in it.  Each directory is entered from the
 * descriptor of the one above and never through a link, so an entry that
 * is exchanged for a link meanwhile is unlinked, and what it leads to is
 * not touched.  A directory more than 64 levels down is first moved up to
 * the top of @name and removed from there, so the time it takes follows
 * the number of entries and not their depth, and one that is interrupted
 * leaves nothing outside @name.  Stops at the first entry that will not go.
 *
 * Returns: %TRUE if nothing has the name now
 *
 * Since: 0.106.0
 */
gboolean clawt_beneath_remove_at(gint          dir,
                                 const gchar  *name,
                                 const gchar  *shown,
                                 GError      **error);

G_END_DECLS
