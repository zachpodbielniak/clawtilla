/*
 * clawt-util.h - Small shared helpers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>

#include "clawt-enums.h"

G_BEGIN_DECLS

/**
 * clawt_expand_path:
 * @path: (nullable): a path that may begin with "~" or contain $XDG_* variables
 *
 * Expands the path spellings the configuration uses.
 *
 * Config files are written by people, who write "~/.clawtilla" and
 * "$XDG_RUNTIME_DIR/clawtilla/daemon.sock" because that is what those
 * places are called.  Passing either to open() verbatim creates a
 * directory named "~" in the working directory, which is a confusing way
 * to discover the expansion was missing.
 *
 * Only $XDG_RUNTIME_DIR, $XDG_DATA_HOME, $XDG_CONFIG_HOME, $XDG_CACHE_HOME
 * and $HOME are expanded, each with the fallback the XDG spec gives it.
 * General environment interpolation is deliberately absent: a config value
 * should not change meaning based on what happened to be exported.
 *
 * Returns: (transfer full) (nullable): the expanded path, or %NULL if
 *   @path was %NULL
 */
gchar *clawt_expand_path(const gchar *path);

/**
 * clawt_boolean_from_text:
 * @text: (nullable): what somebody typed
 * @out: (out) (optional): the value, when it is one
 *
 * Reads a yes or a no: true, yes, on or 1; false, no, off or 0; in any
 * case.  The words clawtilla.yaml takes, so a value means the same on a
 * command line as in the file.
 *
 * A word that is neither is not a no.  Read as one it saved a routine
 * switched off when somebody had typed `enabled=on` (VENTURE #1002).
 * Since: 0.102.0
 *
 * Returns: %FALSE, with @out untouched, when @text is not one of them
 */
gboolean clawt_boolean_from_text(const gchar *text,
                                 gboolean    *out);

/**
 * clawt_ensure_dir:
 * @path: directory to create
 * @mode: permissions for any directory created
 * @error: (out) (optional): return location for a #GError
 *
 * Creates @path and any missing parents, then verifies the mode.
 *
 * The verification is the point: g_mkdir_with_parents() applies @mode
 * subject to the umask, so asking for 0700 on a machine with a permissive
 * umask silently gives 0755 -- which for a directory holding credentials is
 * the whole problem.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_ensure_dir(const gchar  *path,
                          gint          mode,
                          GError      **error);

/**
 * CLAWT_CLOCK_SLACK_USEC:
 *
 * How far ahead of the clock a time clawtilla itself wrote down may be
 * and still be believed.  Time sync moves a clock by seconds; a time this
 * far ahead was written while the clock was wrong.
 */
#define CLAWT_CLOCK_SLACK_USEC ((gint64)300 * G_USEC_PER_SEC)

/**
 * clawt_clock_is_due:
 * @now_us: the time now
 * @due_us: when it is due: a time clawtilla worked out as "then, plus
 *   @wait_us"
 * @wait_us: how long after "then" that is
 *
 * Whether something that recurs is due, when the clock may have been set
 * back since the last time.
 *
 * Something due further ahead than it ever waits was put there by a clock
 * that has been corrected since: it is due now.  Waiting for the clock to
 * reach it held a routine silent for as long as the clock had been ahead,
 * a month in one case, with nothing said (VENTURE #1024).
 *
 * All three in microseconds.
 *
 * Returns: %TRUE when it is due
 */
gboolean clawt_clock_is_due(gint64 now_us,
                            gint64 due_us,
                            gint64 wait_us);

/**
 * clawt_append_line:
 * @path: the file, made with mode 0600 when it is not there
 * @line: the record, without its newline
 * @error: (out) (optional): return location for a #GError
 *
 * Adds @line to a file of one record per line.
 *
 * A record goes in whole or not at all: an append a full disk cut short
 * is taken back, and one that something else left without its newline is
 * ended first.  Left where it was, the fragment took the next good record
 * with it, since the two then made one line nobody could read.
 *
 * On failure `errno` is the reason, for a caller that tries again when
 * there is room; a second try never leaves the record there twice.
 *
 * Returns: %TRUE when the whole line is in the file
 */
gboolean clawt_append_line(const gchar  *path,
                           const gchar  *line,
                           GError      **error);

/**
 * clawt_append_line_to_fd:
 * @fd: a file opened for reading and appending (O_RDWR | O_APPEND)
 * @line: the record, without its newline
 * @path: what to call the file in an error
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_append_line() for a caller that keeps the file open.
 *
 * Returns: %TRUE when the whole line is in the file
 */
gboolean clawt_append_line_to_fd(gint          fd,
                                 const gchar  *line,
                                 const gchar  *path,
                                 GError      **error);

/**
 * clawt_write_file_atomic:
 * @path: file to write
 * @contents: data to write
 * @length: length of @contents, or -1 if NUL-terminated
 * @mode: permissions for the file
 * @keep_backup: whether to keep the previous contents as "@path.bak"
 * @error: (out) (optional): return location for a #GError
 *
 * Writes a file by creating a temporary alongside it and renaming, so a
 * crash or a full disk leaves the original intact rather than truncated.
 * The temporary has a unique name (g_mkstemp() in the same directory), is
 * given @mode before any byte is written, and renamed into place, so two
 * threads of one process writing the same path never share a temporary
 * and each rename puts one whole file in place.  It is not fsync()ed, the
 * same as the g_file_set_contents() temporary it replaced.
 *
 * The backup is a copy of the file, made first, so @path always names a
 * whole file: the old one until the new one replaces it.  A @path that is
 * a link is replaced by a file, and the link itself becomes the backup.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_write_file_atomic(const gchar  *path,
                                 const gchar  *contents,
                                 gssize        length,
                                 gint          mode,
                                 gboolean      keep_backup,
                                 GError      **error);

/**
 * clawt_check_line:
 * @what: what @text is, for the message ("the room's name")
 * @text: (nullable): the text
 * @error: (out) (optional): return location for a #GError
 *
 * Whether @text is one line of ordinary text: valid UTF-8 with no control
 * character, line break or Unicode line separator.  For a name, a title or
 * a label, which is stored in YAML and drawn on one line everywhere.
 *
 * Returns: %TRUE when it is, or is %NULL
 */
gboolean clawt_check_line(const gchar  *what,
                          const gchar  *text,
                          GError      **error);

/**
 * clawt_check_prose:
 * @what: what @text is, for the message
 * @text: (nullable): the text
 * @error: (out) (optional): return location for a #GError
 *
 * As clawt_check_line(), for text that may run over several lines: tabs
 * and line breaks (`\n`, `\r\n`) are allowed, and nothing else that
 * clawt_check_line() refuses.
 *
 * Returns: %TRUE when it is, or is %NULL
 */
gboolean clawt_check_prose(const gchar  *what,
                           const gchar  *text,
                           GError      **error);

/**
 * clawt_create_file_exclusive:
 * @path: file to create
 * @contents: data to write
 * @length: length of @contents, or -1 if NUL-terminated
 * @mode: permissions for the file
 * @error: (out) (optional): return location for a #GError
 *
 * Creates @path with @contents only if nothing is there, atomically:
 * the contents go to a temporary alongside it, which is then hard-linked
 * into place (link(2) refuses an existing name), so the file appears
 * whole or not at all, and a file somebody else created a moment ago is
 * never replaced.  On a file system without hard links it falls back to
 * open(O_CREAT|O_EXCL), which keeps the "never replaced" half.
 *
 * Returns: %TRUE when the file was created; %FALSE with
 *   %G_IO_ERROR_EXISTS when it was already there (nothing is written),
 *   or another error when the write failed
 */
gboolean clawt_create_file_exclusive(const gchar  *path,
                                     const gchar  *contents,
                                     gssize        length,
                                     gint          mode,
                                     GError      **error);

/**
 * clawt_replace_file_if_unchanged:
 * @path: file to replace
 * @expected: what @path must still hold, or %NULL if it must not exist
 * @contents: the new contents
 * @length: length of @contents, or -1 if NUL-terminated
 * @mode: permissions for the file
 * @error: (out) (optional): return location for a #GError
 *
 * Replaces @path as clawt_write_file_atomic() does, but only if it still
 * holds @expected: the file is read again after the new contents are on
 * disk and immediately before the rename, so an edit made since the
 * caller read it is kept rather than overwritten.  POSIX has no
 * compare-and-rename, so a write landing between that last read and the
 * rename itself can still be lost; the window is the length of one
 * rename(2), not the length of a plan.  With @expected %NULL this is
 * clawt_create_file_exclusive().
 *
 * Returns: %TRUE when replaced; %FALSE with %G_IO_ERROR_WRONG_ETAG when
 *   the file had changed (nothing is written), %G_IO_ERROR_EXISTS when
 *   @expected was %NULL and the file exists, or another error
 */
gboolean clawt_replace_file_if_unchanged(const gchar  *path,
                                         const gchar  *expected,
                                         const gchar  *contents,
                                         gssize        length,
                                         gint          mode,
                                         GError      **error);

/**
 * clawt_copy_tree:
 * @source: the directory to copy
 * @target: where to put it
 * @keep_git: whether to copy `.git` directories too
 * @copied: (out) (optional): how many files were written
 * @error: (out) (optional): return location for a #GError
 *
 * Copies a directory tree, recursively.
 *
 * `.git` is skipped unless @keep_git, because the usual reason to copy
 * a directory into somebody else's tree is to take the contents and not
 * the history -- and a nested repository inside a workspace is a thing
 * that surprises people much later.
 *
 * Symbolic links are copied as links rather than followed: a link
 * pointing outside the source would otherwise pull in whatever it
 * pointed at.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_copy_tree(const gchar  *source,
                         const gchar  *target,
                         gboolean      keep_git,
                         guint        *copied,
                         GError      **error);

/**
 * clawt_generate_id:
 * @prefix: (nullable): a short prefix, or %NULL
 *
 * Generates a sortable unique identifier: a millisecond timestamp in base32
 * followed by randomness, so ids sort by creation time.
 *
 * Sortability is what makes a mailbox query cheap -- ordering by id is
 * ordering by arrival, with no separate index.
 *
 * The randomness is `g_random_*`, which is a Mersenne Twister: an id is
 * unique, not unguessable.  Never spend one as a capability -- use
 * clawt_generate_token(), which reads /dev/urandom, for anything whose
 * secrecy is what grants access.
 *
 * Returns: (transfer full): a new identifier
 */
gchar *clawt_generate_id(const gchar *prefix);

/**
 * clawt_id_get_time_ms:
 * @id: (nullable): an identifier, ideally one clawt_generate_id() made
 *
 * The millisecond @id was generated in, read back out of its first ten
 * characters (after a prefix's dash, when it has one).
 *
 * For ordering two things that were stamped at different resolutions.
 * A #ClawtMessage carries its time in whole seconds, but its id carries
 * the millisecond, so a turn step stamped in microseconds can still be
 * put on the right side of a message from the same second -- which is
 * where a fast agent's first step and the prompt that started it land.
 *
 * Returns: milliseconds since the epoch, or -1 when @id is not in that
 *   form (an id somebody else chose, or %NULL)
 */
gint64 clawt_id_get_time_ms(const gchar *id);

/**
 * clawt_redact_secrets:
 * @text: text that may contain credentials
 *
 * Replaces anything that looks like a credential with a placeholder.
 *
 * Applied when writing the event log, transcripts and the transcript
 * index, not when displaying them.  A transcript is replayed into every
 * context rebuild, so a leaked key in one is permanent; redacting at
 * display time would leave the original on disk forever.
 *
 * Best effort, and deliberately so: it matches assignments, well-known
 * token shapes, the value after an `Authorization:` header or a bare
 * `Bearer`, the password in a URL (`https://user:pass@host`), and a private
 * key from its BEGIN line to its END line, or to where a cut one stops.  An
 * opaque OAuth access token pasted on its own has no shape to recognise and
 * will not be caught, so this is a net over the places
 * a credential is written by accident -- never a boundary a secret is
 * allowed to be on the wrong side of.
 *
 * Returns: (transfer full): the redacted text
 */
/**
 * clawt_canonicalize_missing:
 * @path: a path that may not exist yet
 *
 * Resolves @path as far as it exists.
 *
 * realpath() fails outright on a path whose last component does not exist
 * yet, which is most write targets.  Resolving the deepest existing
 * parent and re-appending the rest gives a file about to be created the
 * same protection: the symlinks and ".." in its parents are collapsed.
 * A "." or ".." in the part that does not exist is collapsed by text
 * against the resolved parent, and the result resolved again, so the
 * answer never carries a ".." for a prefix comparison to misread.
 *
 * Returns: (transfer full): the resolved path
 */
gchar *clawt_canonicalize_missing(const gchar *path);

/**
 * clawt_normalize_path_lexically:
 * @path: (nullable): a path, absolute or relative
 *
 * Collapses "." and ".." by text alone, touching no filesystem.
 *
 * The companion to clawt_canonicalize_missing() for a path that names
 * *another machine's* filesystem.  realpath() is the right answer when
 * the path is here and the wrong one when it is not: over ssh the whole
 * path is unresolvable locally, so clawt_canonicalize_missing() walks up
 * to "/" and hands back the string it was given -- ".." and all.  A
 * containment check then reads "/srv/work/../../etc/shadow" as being
 * inside "/srv/work", because it is a prefix with a separator after it,
 * while the *remote* kernel resolves the "..". That is an escape, and it
 * is why the remote sandbox does not share the local canonicaliser.
 *
 * ".." above the root of an absolute path is dropped rather than kept,
 * which is what the kernel does with "/..".  In a relative path a
 * leading ".." has nothing to cancel against and is kept, so the caller
 * can still see that it escapes.
 *
 * What this deliberately cannot do is resolve a symlink -- the file is
 * on the other machine.  A remote symlink pointing out of the allowed
 * tree is not visible to this check, and clawt_sandbox_describe() says
 * so rather than implying the boundary is complete.
 *
 * Returns: (transfer full) (nullable): the normalised path, or %NULL if
 *   @path was %NULL
 */
gchar *clawt_normalize_path_lexically(const gchar *path);

/**
 * clawt_path_is_within:
 * @path: a canonical path
 * @root: a canonical directory
 *
 * Whether @path is @root or sits underneath it.
 *
 * A plain prefix test is not enough -- "/home/zach/srcevil" starts with
 * "/home/zach/src" and is somewhere else entirely -- so the next
 * character must be a separator.  Every containment check in clawtilla
 * goes through this one function: two implementations of this test is how
 * one of them ends up subtly more permissive than the other.
 *
 * Returns: %TRUE if @path is contained by @root
 */
gboolean clawt_path_is_within(const gchar *path, const gchar *root);

/**
 * clawt_remove_tree:
 * @path: the directory to remove
 * @root: the directory it must be inside
 * @error: (out) (optional): return location for a #GError
 *
 * Removes @path and everything in it, refusing anything that is not
 * within @root.
 *
 * The guard is the point.  This is reached from "remove this agent and
 * everything it owns", where the paths come from configuration somebody
 * edits -- a workspace root left empty, or pointing at a home
 * directory, turns a tidy-up into a catastrophe, and there is no undo
 * to reach for afterwards.
 *
 * Links are removed and never followed, also one put in place of a
 * directory while the removal runs: what is under @root can be an
 * agent's to write.
 *
 * A @path that does not exist is success: the caller asked for it gone.
 *
 * Returns: %TRUE when nothing is left at @path
 */
gboolean clawt_remove_tree(const gchar  *path,
                           const gchar  *root,
                           GError      **error);

/**
 * clawt_generate_token:
 * @error: (out) (optional): return location for a #GError
 *
 * Generates a shared secret: 32 bytes from the kernel's random pool,
 * hex-encoded.
 *
 * Deliberately not clawt_generate_id().  Ids are seeded from GLib's
 * Mersenne Twister and appear in message ids, task ids and log lines, so
 * anyone who can read a transcript can recover the generator state and
 * predict the next value.  That is fine for an identifier and useless for
 * a secret.
 *
 * Returns: (transfer full) (nullable): the token, or %NULL if the random
 *   pool could not be read
 */
gchar *clawt_generate_token(GError **error);

/**
 * CLAWT_MAX_SOCKET_PATH:
 *
 * The longest unix socket path the kernel will accept.
 *
 * sockaddr_un.sun_path is 108 bytes on Linux including the terminator.
 * Exceeding it does not fail where you would expect: the bind appears to
 * succeed and the socket file is simply not where you asked for it, which
 * surfaces much later as a confusing "no such file or directory" from
 * something else entirely.
 */
#define CLAWT_MAX_SOCKET_PATH 107

/**
 * clawt_check_socket_path:
 * @path: the socket path to bind
 * @error: (out) (optional): return location for a #GError
 *
 * Checks a unix socket path is short enough to bind.
 *
 * Returns: %TRUE if the path can be used
 */
gboolean clawt_check_socket_path(const gchar *path, GError **error);

/**
 * clawt_remove_stale_socket:
 * @path: a unix socket path somebody is about to bind, or wait for
 * @error: (out) (optional): return location for a #GError
 *
 * Removes a socket file nothing is listening on, so that waiting for the
 * path to appear waits for the new listener rather than finding the old
 * file at once.  Only a connection that is *refused* counts as nothing
 * listening: a listener that is merely busy still accepts at the kernel,
 * and is left alone.  Anything at @path that is not a socket is left
 * alone too.
 *
 * Returns: %TRUE when nothing stale is left at @path; %FALSE with
 *   %CLAWT_ERROR_ALREADY_EXISTS when something is listening on it, or
 *   another error when it could not be removed
 *
 * Since: 0.96.0
 */
gboolean clawt_remove_stale_socket(const gchar *path, GError **error);

/**
 * clawt_build_child_environment:
 * @extra: (element-type utf8 utf8) (nullable): variables to add
 *
 * Builds the environment a spawned child gets: a fixed allowlist taken
 * from this process, plus whatever @extra names.
 *
 * Never the daemon's environment wholesale.  A stray ANTHROPIC_API_KEY
 * reaching a subscription CLI quietly moves it onto pay-as-you-go billing
 * nobody agreed to, and a stray SSH_AUTH_SOCK hands an agent every key in
 * the user's agent.  Both spawn paths -- the supervised agent process and
 * a command run on a host computer -- use this, because an allowlist that
 * covers only one of them protects nothing.
 *
 * Returns: (transfer full) (array zero-terminated=1): the environment
 */
GStrv clawt_build_child_environment(GHashTable *extra);

/**
 * clawt_cli_path_variable:
 * @provider: (nullable): an agent's `model.provider`
 *
 * Returns: (nullable): the environment variable the provider reads its
 *   program's path from (CODEX_PATH for codex-cli, ...), or %NULL for a
 *   provider that has none (VENTURE #226)
 */
const gchar *clawt_cli_path_variable(const gchar *provider);

/**
 * clawt_find_cli:
 * @name: a program name, `codex`
 *
 * Looks @name up the way a person's shell would find a CLI they
 * installed: the process's PATH, then ~/.local/bin, ~/.npm-global/bin,
 * ~/.local/share/npm/bin and /usr/local/bin -- or, when set,
 * clawt_set_cli_search_dirs()'s list instead of all of those.
 *
 * Returns: (transfer full) (nullable): the absolute path of an
 *   executable, or %NULL
 */
gchar *clawt_find_cli(const gchar *name);

/**
 * clawt_set_cli_search_dirs:
 * @dirs: (nullable) (array zero-terminated=1): where clawt_find_cli()
 *   looks, replacing its default list; %NULL for the default
 *
 * For tests.
 */
void clawt_set_cli_search_dirs(const gchar * const *dirs);

/**
 * clawt_set_own_bindir:
 * @bindir: (nullable): the directory clawtilla's programs are in, or
 *   %NULL to forget it
 *
 * Tells clawt_build_child_environment() where this installation's
 * programs are (VENTURE #220).  From then on every child's PATH starts
 * with @bindir -- unless it is already on it -- and, when @bindir holds an
 * executable `clawtilla`, CLAWTILLA_BIN names it.  Set once, at daemon
 * start, from the daemon's own executable: a routine or a condition that
 * runs `clawtilla ...` then finds the CLI however the daemon was
 * started, a systemd user unit with PREFIX=~/.local included.  The
 * existence check happens here, once, not per child.
 */
void clawt_set_own_bindir(const gchar *bindir);

/**
 * clawt_get_own_bindir:
 *
 * Returns: (nullable): what clawt_set_own_bindir() was given
 */
const gchar *clawt_get_own_bindir(void);

/**
 * clawt_timeout_add_seconds:
 * @interval: seconds between calls
 * @function: (scope notified): what to call
 * @data: data for @function
 *
 * Adds a repeating timer to the *thread-default* main context.
 *
 * g_timeout_add_seconds() always uses the global default context, which
 * for a daemon embedded in another program -- one that runs its own loop
 * on its own context -- means the timer never fires at all.  That has
 * silently disabled a keepalive and a restart policy here already, so
 * every periodic timer in clawtilla goes through this.
 *
 * Returns: (transfer full): the source; destroy it to cancel
 */
GSource *clawt_timeout_add_seconds(guint       interval,
                                   GSourceFunc function,
                                   gpointer    data);

/**
 * clawt_timeout_add_seconds_full:
 * @interval: seconds between calls
 * @function: (scope notified): what to call
 * @data: data for @function
 * @notify: (nullable): called when the source is destroyed
 *
 * As clawt_timeout_add_seconds(), for a timer whose data has to be freed.
 *
 * A one-shot timer that returns %G_SOURCE_REMOVE cannot free its own
 * data on every path -- the source is also destroyed when whoever armed
 * it gives up first, and that path never reaches the callback.  Handing
 * the free to the source is the only spelling that covers both.
 *
 * Returns: (transfer full): the source; destroy it to cancel
 */
GSource *clawt_timeout_add_seconds_full(guint          interval,
                                        GSourceFunc    function,
                                        gpointer       data,
                                        GDestroyNotify notify);

/**
 * clawt_secure_equals:
 * @a: (nullable): one value
 * @b: (nullable): the other
 *
 * Compares two secrets in time that does not depend on their contents.
 *
 * `strcmp()` stops at the first byte that differs, so the time it takes
 * says how much of the secret the caller guessed right -- and a webhook
 * endpoint can be called as often as somebody likes, which is exactly
 * the setting where that leak is worth an attacker's while. GLib has no
 * such helper, so this is it.
 *
 * There is no early return, the length difference is folded into the
 * same accumulator as the bytes, and %NULL is never equal to anything
 * including %NULL: a missing secret compared against a missing header
 * must not authenticate a delivery.
 *
 * Returns: %TRUE if @a and @b are the same string
 */
gboolean clawt_secure_equals(const gchar *a, const gchar *b);

gchar *clawt_redact_secrets(const gchar *text);

/**
 * CLAWT_REDACT_COULD_RUN:
 *
 * What clawt_redact_for_approval_kinds() adds to the kinds when the command
 * a value was masked in may hand it on to something that runs it.
 */
#define CLAWT_REDACT_COULD_RUN "something the command could run"

/**
 * clawt_redact_for_approval:
 * @text: (nullable): text somebody is asked to approve
 * @prose: whether it is a message or a file's contents, rather than what
 *   may be a command line
 *
 * clawt_redact_for_approval_kinds() for a caller that does not say what
 * was masked.
 *
 * Returns: (transfer full) (nullable): the text to show
 */
gchar *clawt_redact_for_approval(const gchar *text, gboolean prose);

/**
 * clawt_redact_for_approval_kinds:
 * @text: (nullable): text somebody is asked to approve
 * @prose: whether it is a message or a file's contents, rather than what
 *   may be a command line
 * @kinds: (nullable) (element-type utf8): where to add what was masked
 *   ("password", "API key or token"), each once; the strings are static
 *
 * clawt_redact_secrets() for the card of an approval, where a mask must
 * not hide anything that could run.  Only the characters of a value that
 * mean nothing to a shell are masked: the mask stops at the first that
 * does, and everything from there is shown.  What stands where a secret
 * would but may be the command itself (`TOKEN= x`, `A=bearer x`), a path,
 * an address, a value the text goes on to use by its name, and a name
 * shaped like a key where a name goes (`npm i sk-proj-...`) are shown
 * whole.
 *
 * It therefore hides less than clawt_redact_secrets(), and whoever shows
 * the result says that something is hidden, and what: @kinds is empty when
 * nothing was, and has %CLAWT_REDACT_COULD_RUN when the command names a
 * shell or another interpreter, or pipes into a program that may be one.
 *
 * Returns: (transfer full) (nullable): the text to show
 */
gchar *clawt_redact_for_approval_kinds(const gchar *text, gboolean prose,
                                       GPtrArray *kinds);

/**
 * ClawtRedactLines:
 * @remaining: lines the private key being read may still run to
 * @idle: lines since one that was part of it
 *
 * What clawt_redact_log_line() remembers from one line to the next.
 * Zeroed is the start.
 */
typedef struct {
    guint remaining;
    guint idle;
} ClawtRedactLines;

/**
 * clawt_redact_log_line:
 * @lines: what is remembered between the lines of one stream
 * @line: (nullable): the next line
 *
 * clawt_redact_secrets() for text that arrives a line at a time.  A
 * private key is known by its first line alone, so the ones after it are
 * taken out until its END line, or until several in a row are not part of
 * one.
 *
 * Returns: (transfer full) (nullable): the redacted line
 */
gchar *clawt_redact_log_line(ClawtRedactLines *lines, const gchar *line);

/**
 * clawt_fts5_phrase:
 * @query: whatever a person or a model typed
 * @error: (out) (optional): return location for a #GError
 *
 * @query as an FTS5 phrase literal, or %NULL with a reason.
 *
 * An FTS5 query is *syntax*, not a search string.  A stray `"` ends the
 * literal, a bare `NOT` is an operator with nothing on its right, and an
 * unbalanced `(` is a parse error -- and every one of those comes back
 * as zero rows rather than as an error, which is indistinguishable from
 * a store that has never held the word.  Doubling the quotes and
 * wrapping the whole thing makes it one phrase, which is what was meant.
 *
 * A query with nothing tokenizable in it -- a lone quote, a row of
 * punctuation -- becomes an *empty* phrase, which matches nothing and
 * looks exactly the same again.  That is refused here with a message
 * saying so, because the one thing a search must never do is answer
 * "no matches" to a question it did not ask.
 *
 * One spelling, used by every FTS5 table in the tree: two would differ
 * exactly once, and the one that differed would be the silent half.
 *
 * Returns: (transfer full) (nullable): the quoted phrase, or %NULL
 */
gchar *clawt_fts5_phrase(const gchar  *query,
                         GError      **error);

/**
 * clawt_utf8_truncate:
 * @text: (nullable): the text to cut
 * @max_bytes: how many bytes the result may occupy
 * @from_end: %TRUE to keep the last @max_bytes, %FALSE to keep the first
 *
 * Cuts @text to @max_bytes without splitting a character.
 *
 * A byte budget applied to UTF-8 lands mid-sequence roughly half the
 * time, and what comes out is not shorter text -- it is text ending in a
 * replacement character, which reads as a corrupt transcript rather than
 * as a truncated one, and which json-glib and sqlite will both carry
 * onwards without complaint.  The cut is moved to the nearest character
 * boundary in the direction that keeps the result within budget.
 *
 * @from_end is what a summariser wants: what a piece of work concluded
 * is at the end of it, so a budget taken off the front records the plan
 * rather than the outcome.
 *
 * Text already inside the budget is copied unchanged, so a caller never
 * has to ask whether it needs to.
 *
 * Returns: (transfer full) (nullable): the cut text, or %NULL for %NULL
 */
gchar *clawt_utf8_truncate(const gchar *text,
                           gsize        max_bytes,
                           gboolean     from_end);

/**
 * clawt_copy_file:
 * @source: a regular file
 * @destination: a file to create or replace, or an existing directory
 *   to copy into under @source's own name
 * @error: (out) (optional): return location for a #GError
 *
 * Copies one file, streamed rather than read whole into memory.  A
 * destination that is a directory -- `cp notes.org agent:/mnt/.../me/`,
 * the documented example -- takes the source's name, as cp(1) does: it
 * used to be handed to g_file_set_contents(), which cannot write a
 * directory, so the example always failed (VENTURE #876).  A source that
 * is a directory is refused by name, since one file is what is copied.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_copy_file(const gchar  *source,
                         const gchar  *destination,
                         GError      **error);

/**
 * clawt_is_valid_id:
 * @id: (nullable): a candidate identifier
 *
 * Whether @id is usable as an agent or room id: non-empty, no more than 64
 * characters, and only lowercase letters, digits, "-" and "_".
 *
 * Ids become directory names, socket names and SQLite filenames, so the
 * character set is restricted at the door rather than escaped at each use.
 *
 * Returns: %TRUE if @id is acceptable
 */
gboolean clawt_is_valid_id(const gchar *id);

/**
 * ClawtSenderKind:
 * @CLAWT_SENDER_OPERATOR: the operator (`user`), or work the operator set
 *   running (`routine`, `trigger`)
 * @CLAWT_SENDER_SYSTEM: clawtilla itself (`clawtilla`)
 * @CLAWT_SENDER_AGENT: an id that could be one of this fleet's agents
 * @CLAWT_SENDER_INTEGRATION: another system relaying for somebody
 *   (`grok:BOT`, `venture:WHO`)
 * @CLAWT_SENDER_REMOTE: an agent in another fleet (`fleet:ALIAS:AGENT`)
 *
 * Who a sender id says it is.  The operator, the system and an
 * integration relaying for the operator may write into a room they are
 * not members of; an agent -- of this fleet or another -- is held to
 * membership, so a sender cannot inherit the operator's reach by being
 * absent from the agent list.
 */
typedef enum {
    CLAWT_SENDER_OPERATOR = 0,
    CLAWT_SENDER_SYSTEM,
    CLAWT_SENDER_AGENT,
    CLAWT_SENDER_INTEGRATION,
    CLAWT_SENDER_REMOTE
} ClawtSenderKind;

/**
 * clawt_sender_kind_of:
 * @sender: (nullable): a sender id
 *
 * Classifies by spelling alone; whether an %CLAWT_SENDER_AGENT id is an
 * agent that exists is the caller's question.  %NULL is the operator,
 * which is what a message with no sender has always meant.
 *
 * Returns: the kind
 */
ClawtSenderKind clawt_sender_kind_of(const gchar *sender);

/**
 * clawt_sender_may_post_anywhere:
 * @sender: (nullable): a sender id
 *
 * Returns: %TRUE for the operator, the system and an integration -- the
 *   senders a room need not list
 */
gboolean clawt_sender_may_post_anywhere(const gchar *sender);

/**
 * clawt_agent_id_is_reserved:
 * @id: (nullable): a candidate agent id
 *
 * Whether @id is a sender name the routing rules key on -- "user",
 * "clawtilla", "routine", "trigger" or "rehearsal" (what a rehearsal's
 * root task is delegated from, which every rehearsal check keys on).  A well-formed id can still be
 * one of these, and an agent that claimed one would inherit its
 * routing treatment wholesale: an agent called "clawtilla" would have
 * every message pass the loop guard unmeasured and close every
 * exchange it spoke into.  Checked beside clawt_is_valid_id() at the
 * two places an agent id enters the system.
 *
 * Returns: %TRUE if @id may not name an agent
 */
gboolean clawt_agent_id_is_reserved(const gchar *id);

/**
 * clawt_color_ink:
 * @hex: (nullable): a colour written as `#rgb` or `#rrggbb`
 *
 * Which of black or white is legible on @hex.
 *
 * `agents.color` is a hex string somebody types into a YAML file, and
 * both clients paint an agent's avatar with it -- so both have to decide
 * what colour the initials go in, and a light background with white
 * initials is unreadable.  One answer, from the sRGB relative luminance
 * the WCAG contrast formula uses, because two would differ for exactly
 * the colours near the boundary.
 *
 * A colour that is not one of the two accepted forms returns %NULL, and
 * the caller falls back to the avatar's own derived colour rather than
 * painting something.  It is also the validation: nothing else checks
 * this key, and it is spliced into a stylesheet.
 *
 * Returns: (nullable): `#000000`, `#ffffff`, or %NULL if @hex is not a
 *   colour this accepts
 */
const gchar *clawt_color_ink(const gchar *hex);

/**
 * CLAWT_AVATAR_TONES:
 *
 * How many derived avatar tones there are: clawt_avatar_tone() answers
 * below this, and clawt_avatar_tone_color() has a colour for each.
 */
#define CLAWT_AVATAR_TONES (8)

/**
 * clawt_avatar_tone:
 * @agent_id: (nullable): the agent the face is for
 * @name: (nullable): its display name, for a face that is nobody's agent
 *
 * Which of the %CLAWT_AVATAR_TONES derived tones an avatar with no
 * configured `agents.color` is drawn in.
 *
 * One function for every client and every place a client draws a face,
 * keyed on the agent's id whenever there is one.  The GTK client let
 * #AdwAvatar hash whatever text it was handed, and the sidebar handed it
 * the display name while the transcript handed it the sender id -- so
 * one agent was two colours on one screen.  The id is what every caller
 * has; the name is only the fallback for a face that is not an agent's.
 *
 * Returns: a tone, below %CLAWT_AVATAR_TONES
 */
guint clawt_avatar_tone(const gchar *agent_id, const gchar *name);

/**
 * clawt_avatar_tone_color:
 * @tone: a tone from clawt_avatar_tone()
 *
 * The colour a client that paints its own faces uses for @tone, as
 * `#rrggbb`.  The web client draws the same tone from its stylesheet
 * instead, so a palette recolours its faces with everything else; the
 * tone, and so which agent shares a colour with which, is the same.
 *
 * Returns: (transfer none): the colour; a tone out of range wraps
 */
const gchar *clawt_avatar_tone_color(guint tone);

/**
 * clawt_avatar_color:
 * @agent_id: (nullable): the agent the face is for
 * @name: (nullable): its display name
 * @configured: (nullable): its `agents.color`, as typed
 *
 * The colour to paint a face in: @configured when clawt_color_ink()
 * accepts it, otherwise the derived tone's colour.  Every face a client
 * paints goes through this, so a configured colour and a derived one
 * are decided in one place.
 *
 * Returns: (transfer none): a `#rgb` or `#rrggbb` colour, never %NULL
 */
const gchar *clawt_avatar_color(const gchar *agent_id, const gchar *name,
                                const gchar *configured);

/**
 * clawt_task_list_caption:
 * @since: when the daemon started, as task.list's `since` says
 * @kept: task.list's `kept`: whether the daemon keeps tasks on disk
 * @retention_days: task.list's `retention_days`, 0 for no limit
 * @now: the current time, as a Unix time
 *
 * The line every client puts over its Tasks and Problems lists, saying
 * what they cover.
 *
 * With a task store (@kept), the live lists are the tasks still open and
 * those that finished in the last day, and everything is kept across a
 * restart for @retention_days; the caption says so and where the rest
 * is.  Without one -- a daemon older than the store, or one whose
 * tasks.db would not open -- it is clawt_held_since_caption()'s sentence,
 * because then a restart really does clear the lists.
 *
 * Returns: (transfer full): one sentence or two
 */
gchar *clawt_task_list_caption(gint64   since,
                               gboolean kept,
                               gint64   retention_days,
                               gint64   now);

/**
 * clawt_task_list_reply_caption:
 * @reply: (nullable): task.list's payload
 * @now: the current time, as a Unix time
 *
 * clawt_task_list_caption() of what @reply says, and, when the daemon had
 * to leave tasks out because together they were too big for one reply
 * (`omitted`), how many and how to see them: a list that is silently
 * short reads as a complete one.
 *
 * Returns: (transfer full): the sentences
 */
gchar *clawt_task_list_reply_caption(JsonObject *reply,
                                     gint64      now);

/**
 * clawt_held_since_caption:
 * @since: when the daemon started, as a Unix time; 0 or less when the
 *   daemon did not say (one older than `since` on task.list)
 * @now: the current time, as a Unix time
 *
 * The caption for a daemon that holds its tasks in memory only -- one
 * older than the task store, or one whose tasks.db would not open --
 * where a restart clears the Tasks and Problems lists.  An empty list
 * straight after one looked like nothing had ever been delegated or
 * broken; this says what the list covers and where the history went
 * instead: the room transcripts, including each team's Problems to look
 * at, which persist.  clawt_task_list_caption() picks between this and
 * the sentence for a daemon that keeps them.
 *
 * Returns: (transfer full): the caption
 */
gchar *clawt_held_since_caption(gint64 since, gint64 now);

/**
 * clawt_time_ago_label:
 * @timestamp: when it happened, in microseconds since the epoch
 * @now: the current time, in the same units
 *
 * How long ago @timestamp was, as `just now`, `4m ago`, `2h ago` or
 * `3d ago`.
 *
 * For a list whose subject *is* recency -- alerts, mailbox items,
 * delegated tasks -- where a wall-clock time is a number the reader has
 * to subtract.  A chat transcript is the other case and uses
 * clawt_chat_time_label() instead: nothing re-renders a message that has
 * not changed, so a relative stamp there goes on saying `2m ago` for an
 * hour.
 *
 * @now is a parameter rather than a call to g_get_real_time() so this is
 * a pure function: both clients and the orchestration tools had their
 * own copy of this arithmetic, and a rule three surfaces apply is one
 * that has to be testable without any of them.
 *
 * A @timestamp in the future reads as `just now` rather than as a
 * negative age -- clocks move backwards, and a list is not the place to
 * report it.
 *
 * Returns: (transfer full): the label
 */
gchar *clawt_time_ago_label(gint64 timestamp, gint64 now);

/**
 * clawt_time_until_label:
 * @timestamp: when it will happen, in microseconds since the epoch
 * @now: the current time, in the same units
 *
 * How long until @timestamp, as `in <1m`, `in 4m`, `in 2h` or `in 3d`,
 * and `now` for a moment already reached -- the forward twin of
 * clawt_time_ago_label(), for a list whose rows are about what happens
 * next: a wait's next check and its expiry.
 *
 * Pure for the same reason: the GTK, web and libregnum clients all draw
 * the waits list, and three copies of this arithmetic would be three
 * places to disagree about whether 59 minutes is "in 59m" or "in 1h".
 *
 * Returns: (transfer full): the label
 */
gchar *clawt_time_until_label(gint64 timestamp, gint64 now);

/**
 * clawt_wait_schedule_label:
 * @last_check_at: the last look, in microseconds, or 0 for none yet
 * @next_check_at: the next look, in microseconds
 * @expires_at: when the wait gives up, in microseconds
 * @now: the current time, in the same units
 *
 * A wait's schedule in one line, as every client's "Waiting for" list
 * draws it: `checked 4m ago · next check in 1m · expires in 23h`, or
 * `not checked yet · first check in <1m · expires in 1d` before the
 * first look.  Built here so the three clients cannot word it three
 * ways.
 *
 * Returns: (transfer full): the line
 */
gchar *clawt_wait_schedule_label(gint64 last_check_at,
                                 gint64 next_check_at,
                                 gint64 expires_at,
                                 gint64 now);

/**
 * clawt_process_parent_of:
 * @pid: the process to ask about
 *
 * The parent of @pid, read from `/proc`.
 *
 * Returns: the parent pid, or 0 if @pid is gone or unreadable
 */
GPid clawt_process_parent_of(GPid pid);

/**
 * clawt_process_descendants:
 * @root: the process whose tree to walk
 *
 * Every process below @root, deepest first.
 *
 * @root itself is never in the result.  That is the whole point of the
 * function: interrupting an agent kills what its libreclaw spawned --
 * the AI CLI and whatever the AI CLI is running -- while libreclaw
 * itself keeps its link, its session and its mailbox.  Killing the root
 * as well would be stopping the agent, which is a different button.
 *
 * Deepest first so a kill walk signals a child before its parent: a
 * parent killed first reparents its children to init, and they are then
 * no longer findable through @root.
 *
 * Reads `/proc/<pid>/status`, not `/proc/<pid>/stat` -- the comm field
 * in the latter is bracketed and may itself contain `)` and spaces, so
 * every naive field split of it is wrong for a process whose name has
 * one.
 *
 * Returns: (transfer full) (element-type GPid): the descendants, deepest
 *   first, empty if there are none
 */
GArray *clawt_process_descendants(GPid root);

/**
 * clawt_process_is_descendant_of:
 * @pid: the process to check
 * @root: the ancestor to look for
 *
 * Whether @pid is still somewhere below @root right now.
 *
 * Asked again immediately before a signal is sent, because a pid read a
 * moment ago may have exited and been reused by then -- and the thing
 * that inherits a recycled pid is somebody else's process.  A stale
 * snapshot is the difference between stopping an agent's work and
 * killing an unrelated program.
 *
 * Returns: %TRUE if @pid descends from @root
 */
gboolean clawt_process_is_descendant_of(GPid pid, GPid root);

/**
 * clawt_process_has_exited:
 * @pid: the process to ask about
 *
 * Whether @pid has already finished, even though the kernel may still
 * list it.
 *
 * A process that has exited stays in `/proc` as a zombie until its
 * parent reaps it, and `kill()` on a zombie *succeeds* while doing
 * nothing.  So a count of processes signalled that trusts kill()'s
 * return value counts a CLI that had already ended as one it stopped --
 * and an agent between turns, whose libreclaw has simply not got round
 * to the wait yet, reports work it never interrupted.
 *
 * Reads the `State:` line of `/proc/<pid>/status`: `Z` (zombie) and
 * `X` (dead) have exited.  A pid that is gone or unreadable has exited
 * too, since there is nothing left to signal.
 *
 * Returns: %TRUE if @pid is a zombie, dead or gone
 */
gboolean clawt_process_has_exited(GPid pid);

/**
 * clawt_command_shell_syntax_refusal:
 * @command: (nullable): a command line as somebody wrote it
 *
 * Whether @command is relying on a shell that will not be there.
 *
 * A command line handed to clawtilla_computer_exec goes through
 * g_shell_parse_argv() and is then spawned directly.  That is shell
 * lexing without shell semantics: quotes and word splitting are applied,
 * and `;`, `&&`, `|`, redirections, backquotes, `$(...)` and `$VAR` all
 * survive into argv as ordinary text.  Nothing errors -- the program
 * runs, exits 0 and prints the rest of the line back -- so an agent
 * reads it as a command that ran and behaved oddly rather than as a
 * command that was never a command.
 *
 * Read from the raw string, before the quotes are gone: after lexing,
 * `grep 'a|b' f` and `a | b` are the same argv, and quoting is the only
 * thing that says which one somebody meant.  Globs are deliberately not
 * flagged, because an unquoted `*.log` reaches the program unchanged and
 * that is sometimes the point.
 *
 * There is no shell because confinement inspects the translated argv.
 * The refusal therefore names `bash -c`, which is inspected the same way
 * rather than being a way around it.
 *
 * Returns: (transfer full) (nullable): a refusal naming the construct
 *   and the way to run it, or %NULL if the command is a plain argv
 */
gchar *clawt_command_shell_syntax_refusal(const gchar *command);

/**
 * clawt_command_line_split:
 * @line: (nullable): a program and its arguments, as somebody typed them
 * @error: return location for a #GError
 *
 * Splits a command line into an argv for a program that will be run
 * directly, never through a shell -- a configured command such as
 * `computer.ssh.wake_command`, edited in a client's text field.
 *
 * Quotes group words as a shell would. A line that leans on a shell
 * operator is refused with clawt_command_shell_syntax_refusal()'s
 * sentence rather than split, because split it would run with the
 * operator as a literal argument and appear to have worked.
 *
 * An empty or blank @line is an empty argv, not an error: it is how a
 * text field says "no command".
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): the
 *   argv, or %NULL with @error set
 */
GStrv clawt_command_line_split(const gchar *line, GError **error);

/**
 * clawt_command_line_join:
 * @argv: (array zero-terminated=1) (nullable): a program and its arguments
 *
 * The one line clawt_command_line_split() turns back into @argv: each
 * word that needs it is quoted, the rest are left as typed, so what a
 * client shows is what it would save.
 *
 * Returns: (transfer full): the line; empty for an empty or %NULL @argv
 */
gchar *clawt_command_line_join(const gchar * const *argv);

/**
 * clawt_log_level_permits:
 * @ceiling: the configured %ClawtLogLevel
 * @level: the level a message was logged at
 *
 * Whether a message at @level reaches a log configured for @ceiling.
 *
 * Lives here rather than in the daemon binary because a rule is easier
 * to get right than to notice: %GLogLevelFlags is a bitmask whose
 * *lower* numeric values are the more severe ones, so "at or above the
 * ceiling" reads as a `<=` and inverting it silently swaps quiet and
 * verbose.
 *
 * A level that is none of the four -- a custom level, or the structured
 * records GLib emits for its own bookkeeping -- is permitted rather than
 * swallowed.  A filter that hides what it does not recognise is how a
 * log stops being a record.
 *
 * Returns: %TRUE if the message should be written
 */
gboolean clawt_log_level_permits(ClawtLogLevel  ceiling,
                                 GLogLevelFlags level);

/*
 * clawt_clip_line: one line, clipped on a character boundary.
 *
 * The gtk-doc block is in clawt-util.c beside the code, as it is for
 * every other symbol here -- two blocks for one identifier is a fatal
 * introspection warning, which is how this was caught.
 */
gchar *clawt_clip_line(const gchar *value, glong limit);

/* Search behavior is documented with its implementation in clawt-util.c. */
gboolean clawt_navigation_matches(const gchar *query, const gchar *text);

/* The three below are documented with their code in clawt-util.c. */
GVariant *clawt_variant_new_string_lossy(const gchar *value);
gchar *clawt_utf8_cap(const gchar *text, gsize cap);
gchar *clawt_utf8_from_bytes(const void *data, gsize length);
gchar *clawt_number_to_text(gdouble value);

G_END_DECLS
