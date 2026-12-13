/*
 * clawt-computer-files.h - Reading, writing and searching files inside a computer
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent with computer.confine_tools has no Read, Write, Edit, Glob or
 * Grep of its own: those are its CLI's, and they run on the host.  These
 * are the same five operations performed *inside* the agent's computer,
 * as commands the backend runs (clawt_computer_exec(),
 * clawt_computer_exec_input()) -- so they go through exactly the
 * confinement, the mounts and the deny list clawtilla_computer_exec
 * does, by the same backend code, and a file's contents travel on a
 * command's standard input and never in its arguments.
 *
 * Every function here blocks for at least one command and belongs on a
 * worker thread.  The scripts they run contain no "/" at all: the host
 * backend's argument scan treats any word with a slash as a path to
 * check, and a script is a word.  Paths reach the scripts as positional
 * arguments, where that scan sees and checks them.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

#include "computer/clawt-computer.h"

G_BEGIN_DECLS

/**
 * CLAWT_COMPUTER_FILES_TIMEOUT_SECONDS:
 *
 * How long one file operation's command may run.  A read or a search
 * that takes longer than this is a search of the wrong directory.
 *
 * Since: 0.89.0
 */
#define CLAWT_COMPUTER_FILES_TIMEOUT_SECONDS (120)

/**
 * CLAWT_COMPUTER_READ_DEFAULT_LIMIT:
 *
 * Lines clawt_computer_file_read() returns when asked for no number.
 *
 * Since: 0.89.0
 */
#define CLAWT_COMPUTER_READ_DEFAULT_LIMIT (2000)

/**
 * CLAWT_COMPUTER_READ_LINE_MAX:
 *
 * Characters of one line clawt_computer_file_read() shows before it cuts
 * the line short and says so.  A minified file is one line.
 *
 * Since: 0.89.0
 */
#define CLAWT_COMPUTER_READ_LINE_MAX (2000)

/**
 * CLAWT_COMPUTER_LIST_DEFAULT_LIMIT:
 *
 * Lines of a glob or grep listing returned when asked for no number.
 *
 * Since: 0.89.0
 */
#define CLAWT_COMPUTER_LIST_DEFAULT_LIMIT (250)

/**
 * clawt_computer_file_read:
 * @self: a #ClawtComputer
 * @path: the file, as the computer spells it
 * @offset: the first line to show, counted from 1; 0 means 1
 * @limit: how many lines; 0 means %CLAWT_COMPUTER_READ_DEFAULT_LIMIT
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * The lines of @path from @offset, numbered like Claude Code's Read
 * (`     1<TAB>text`), with a closing note naming the next offset when
 * there are more.  Blocking.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL with @error
 *
 * Since: 0.89.0
 */
gchar *clawt_computer_file_read(ClawtComputer  *self,
                                const gchar    *path,
                                guint           offset,
                                guint           limit,
                                GCancellable   *cancellable,
                                GError        **error);

/**
 * clawt_computer_file_write:
 * @self: a #ClawtComputer
 * @path: the file, as the computer spells it
 * @content: what it is to hold, whole
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * Writes @content to @path, creating its directory if it has none, on
 * the command's standard input.  Refused inside a read-only mount
 * (clawt_computer_file_check_writable()).  Blocking.
 *
 * Returns: (transfer full) (nullable): a sentence saying what was
 *   written, or %NULL with @error
 *
 * Since: 0.89.0
 */
gchar *clawt_computer_file_write(ClawtComputer  *self,
                                 const gchar    *path,
                                 const gchar    *content,
                                 GCancellable   *cancellable,
                                 GError        **error);

/**
 * clawt_computer_file_edit:
 * @self: a #ClawtComputer
 * @path: the file, as the computer spells it
 * @old_string: the exact text to replace
 * @new_string: what to put in its place
 * @replace_all: replace every occurrence rather than requiring one
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * Claude Code's Edit, inside the computer: @old_string must occur
 * exactly once unless @replace_all, and the file is read and written
 * back whole -- no larger than %CLAWT_COMPUTER_MAX_OUTPUT_BYTES, and
 * UTF-8.  Blocking.
 *
 * Returns: (transfer full) (nullable): a sentence saying what changed,
 *   or %NULL with @error
 *
 * Since: 0.89.0
 */
gchar *clawt_computer_file_edit(ClawtComputer  *self,
                                const gchar    *path,
                                const gchar    *old_string,
                                const gchar    *new_string,
                                gboolean        replace_all,
                                GCancellable   *cancellable,
                                GError        **error);

/**
 * clawt_computer_file_glob:
 * @self: a #ClawtComputer
 * @pattern: a glob such as `**` `/` `*.c`; `**` crosses directories
 * @directory: where to match it, as the computer spells it
 * @offset: listing lines to skip
 * @limit: listing lines to show; 0 means %CLAWT_COMPUTER_LIST_DEFAULT_LIMIT
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * The paths under @directory matching @pattern, one per line, sorted.
 * bash's globstar when the computer has bash; otherwise `find`, filtered
 * here.  Blocking.
 *
 * Returns: (transfer full) (nullable): the listing, or %NULL with @error
 *
 * Since: 0.89.0
 */
gchar *clawt_computer_file_glob(ClawtComputer  *self,
                                const gchar    *pattern,
                                const gchar    *directory,
                                guint           offset,
                                guint           limit,
                                GCancellable   *cancellable,
                                GError        **error);

/**
 * clawt_computer_file_grep:
 * @self: a #ClawtComputer
 * @pattern: a regular expression
 * @path: the file or directory to search, as the computer spells it
 * @glob: (nullable): only files whose names match this
 * @ignore_case: match regardless of case
 * @files_only: list the matching files rather than the matching lines
 * @context: lines of context around each match
 * @offset: listing lines to skip
 * @limit: listing lines to show; 0 means %CLAWT_COMPUTER_LIST_DEFAULT_LIMIT
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * ripgrep in the computer when it has one, `grep -r` otherwise.  No
 * match is an answer, not an error.  Blocking.
 *
 * Returns: (transfer full) (nullable): the listing, or %NULL with @error
 *
 * Since: 0.89.0
 */
gchar *clawt_computer_file_grep(ClawtComputer  *self,
                                const gchar    *pattern,
                                const gchar    *path,
                                const gchar    *glob,
                                gboolean        ignore_case,
                                gboolean        files_only,
                                guint           context,
                                guint           offset,
                                guint           limit,
                                GCancellable   *cancellable,
                                GError        **error);

/**
 * clawt_computer_file_check_writable:
 * @self: a #ClawtComputer
 * @path: the file, as the computer spells it
 * @error: (out) (optional): return location for a #GError
 *
 * Refuses a write into a mount declared `mode: ro`.  A container or VM's
 * kernel would refuse it too, with a worse message; on a host computer
 * without bubblewrap nothing else would, which is the reason it is
 * checked here for every backend.  Only an absolute path can be matched
 * against a mount; a relative one is left to the backend.
 *
 * Returns: %TRUE when nothing here forbids the write
 *
 * Since: 0.89.0
 */
gboolean clawt_computer_file_check_writable(ClawtComputer  *self,
                                            const gchar    *path,
                                            GError        **error);

/**
 * clawt_computer_file_replace:
 * @text: the file's contents
 * @old_string: the exact text to replace
 * @new_string: what to put in its place
 * @replace_all: replace every occurrence
 * @count: (out) (optional): how many were replaced
 * @error: (out) (optional): return location for a #GError
 *
 * The edit itself, apart from any computer: refuses an empty or
 * unchanged @old_string, one that is not found, and -- unless
 * @replace_all -- one found more than once, naming how often.
 *
 * Returns: (transfer full) (nullable): the new contents, or %NULL with
 *   @error
 *
 * Since: 0.89.0
 */
gchar *clawt_computer_file_replace(const gchar  *text,
                                   const gchar  *old_string,
                                   const gchar  *new_string,
                                   gboolean      replace_all,
                                   guint        *count,
                                   GError      **error);

G_END_DECLS
