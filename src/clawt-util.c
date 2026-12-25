/*
 * clawt-util.c - Small shared helpers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "clawt-util.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <errno.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

gchar *
clawt_expand_path(const gchar *path)
{
    static const struct {
        const gchar *name;
        const gchar *(*getter)(void);
    } vars[] = {
        { "$XDG_RUNTIME_DIR", NULL },
        { "$XDG_DATA_HOME",   NULL },
        { "$XDG_CONFIG_HOME", NULL },
        { "$XDG_CACHE_HOME",  NULL },
        { "$HOME",            NULL }
    };
    g_autofree gchar *work = NULL;
    gsize i;

    if (path == NULL)
        return NULL;

    work = g_strdup(path);

    for (i = 0; i < G_N_ELEMENTS(vars); i++) {
        const gchar *replacement = NULL;
        g_autofree gchar *fallback = NULL;
        gchar *expanded;

        if (strstr(work, vars[i].name) == NULL)
            continue;

        if (g_strcmp0(vars[i].name, "$XDG_RUNTIME_DIR") == 0) {
            replacement = g_get_user_runtime_dir();
        } else if (g_strcmp0(vars[i].name, "$XDG_DATA_HOME") == 0) {
            replacement = g_get_user_data_dir();
        } else if (g_strcmp0(vars[i].name, "$XDG_CONFIG_HOME") == 0) {
            replacement = g_get_user_config_dir();
        } else if (g_strcmp0(vars[i].name, "$XDG_CACHE_HOME") == 0) {
            replacement = g_get_user_cache_dir();
        } else {
            replacement = g_get_home_dir();
        }

        if (replacement == NULL) {
            fallback = g_build_filename(g_get_home_dir(), ".local", NULL);
            replacement = fallback;
        }

        expanded = g_strdup(work);
        {
            g_auto(GStrv) parts = g_strsplit(expanded, vars[i].name, -1);
            g_free(expanded);
            expanded = g_strjoinv(replacement, parts);
        }

        g_free(work);
        work = expanded;
    }

    /*
     * "~" is only a home directory at the start of a path.  A file genuinely
     * called "back~up" in some directory is not, and rewriting it would be a
     * silent corruption rather than a helpful expansion.
     */
    if (work[0] == '~' && (work[1] == '/' || work[1] == '\0')) {
        gchar *expanded = g_build_filename(g_get_home_dir(),
                                           work[1] != '\0' ? work + 2 : "",
                                           NULL);
        g_free(work);
        work = expanded;
    }

    return g_steal_pointer(&work);
}

gboolean
clawt_boolean_from_text(const gchar *text, gboolean *out)
{
    static const struct {
        const gchar *word;
        gboolean     value;
    } words[] = {
        { "true", TRUE },   { "yes", TRUE }, { "on", TRUE },   { "1", TRUE },
        { "false", FALSE }, { "no", FALSE }, { "off", FALSE }, { "0", FALSE }
    };
    gsize i;

    if (text == NULL)
        return FALSE;

    for (i = 0; i < G_N_ELEMENTS(words); i++) {
        if (g_ascii_strcasecmp(text, words[i].word) != 0)
            continue;

        if (out != NULL)
            *out = words[i].value;
        return TRUE;
    }

    return FALSE;
}

gboolean
clawt_ensure_dir(const gchar *path, gint mode, GError **error)
{
    g_autofree gchar *expanded = NULL;

    g_return_val_if_fail(path != NULL, FALSE);

    expanded = clawt_expand_path(path);

    if (g_mkdir_with_parents(expanded, mode) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not create directory %s: %s",
                    expanded, g_strerror(errno));
        return FALSE;
    }

    /*
     * g_mkdir_with_parents() applies mode through the umask, so asking for
     * 0700 on a machine with a permissive umask quietly yields 0755.  For a
     * directory holding credentials that is the entire problem, so the mode
     * is set again explicitly rather than requested and hoped for.
     */
    if (g_chmod(expanded, mode) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not set mode %o on %s: %s",
                    (guint)mode, expanded, g_strerror(errno));
        return FALSE;
    }

    return TRUE;
}

/* Write the whole buffer. A short write is retried; EINTR is not an error. */
static gboolean
write_fd_all(gint fd, const gchar *contents, gsize to_write, const gchar *path,
             GError **error)
{
    gsize done = 0;

    while (done < to_write) {
        gssize n = write(fd, contents + done, to_write - done);

        if (n < 0 && errno == EINTR)
            continue;

        if (n <= 0) {
            gint saved = errno;

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "could not write %s: %s", path, g_strerror(saved));
            errno = saved;
            return FALSE;
        }

        done += (gsize)n;
    }

    return TRUE;
}

gboolean
clawt_clock_is_due(gint64 now_us, gint64 due_us, gint64 wait_us)
{
    return now_us >= due_us ||
           due_us - now_us > wait_us + CLAWT_CLOCK_SLACK_USEC;
}

gboolean
clawt_append_line_to_fd(gint fd, const gchar *line, const gchar *path,
                        GError **error)
{
    g_autoptr(GString) text = g_string_new(NULL);
    struct stat info;
    gboolean locked;
    gboolean known;
    gchar last;

    g_return_val_if_fail(fd >= 0, FALSE);
    g_return_val_if_fail(line != NULL, FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    /*
     * Held for one line, so that what is cut off below is only ever our
     * own.  Never waited for: some of these files an agent can open, and
     * one that sat on the lock would hold a thread of the daemon.  Without
     * it the line is added all the same, and nothing is cut off.
     */
    locked = flock(fd, LOCK_EX | LOCK_NB) == 0;
    known = fstat(fd, &info) == 0 && S_ISREG(info.st_mode);

    /* A fragment somebody was killed over, or an old daemon left. */
    if (known && info.st_size > 0 &&
        pread(fd, &last, 1, info.st_size - 1) == 1 && last != '\n')
        g_string_append_c(text, '\n');

    g_string_append(text, line);
    g_string_append_c(text, '\n');

    if (!write_fd_all(fd, text->str, text->len, path, error)) {
        gint why = errno;

        /* The part of it that did go in is worth nothing: take it back. */
        if (locked && known && ftruncate(fd, info.st_size) != 0)
            g_debug("%s: a cut line stays: %s", path, g_strerror(errno));

        if (locked)
            flock(fd, LOCK_UN);

        errno = why;
        return FALSE;
    }

    if (locked)
        flock(fd, LOCK_UN);

    return TRUE;
}

gboolean
clawt_append_line(const gchar *path, const gchar *line, GError **error)
{
    gboolean ok;
    gint why;
    gint fd;

    g_return_val_if_fail(path != NULL, FALSE);
    g_return_val_if_fail(line != NULL, FALSE);

    fd = g_open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);

    if (fd < 0) {
        why = errno;
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not open %s: %s", path, g_strerror(why));
        errno = why;
        return FALSE;
    }

    ok = clawt_append_line_to_fd(fd, line, path, error);
    why = errno;
    close(fd);
    errno = why;
    return ok;
}

/*
 * Copies the regular file @from to @to, whole or not at all, with its
 * mode: the backup of a file about to be replaced.  @from is opened
 * without following a link, so what is copied is the file that was asked
 * about and not one somebody put a link to in its place.
 */
static gboolean
copy_backup(const gchar *from, const gchar *to, GError **error)
{
    g_autofree gchar *tmp_path = g_strdup_printf("%s.tmp-XXXXXX", to);
    gchar buffer[16384];
    struct stat st;
    gboolean copied = FALSE;
    gint in;
    gint out;
    gint saved;

    in = open(from, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (in < 0 || fstat(in, &st) != 0 || !S_ISREG(st.st_mode)) {
        saved = in < 0 ? errno : EINVAL;
        if (in >= 0)
            close(in);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not back up %s: %s", from, g_strerror(saved));
        return FALSE;
    }

    out = g_mkstemp(tmp_path);
    if (out < 0) {
        saved = errno;
        close(in);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not back up %s: %s", from, g_strerror(saved));
        return FALSE;
    }

    if (fchmod(out, st.st_mode & 07777) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not back up %s: %s", from, g_strerror(errno));
    } else {
        for (;;) {
            gssize n = read(in, buffer, sizeof buffer);

            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "could not back up %s: %s", from,
                            g_strerror(errno));
                break;
            }
            if (n == 0) {
                copied = TRUE;
                break;
            }
            if (!write_fd_all(out, buffer, (gsize)n, tmp_path, error))
                break;
        }
    }

    close(in);
    if (close(out) != 0 && copied) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not back up %s: %s", from, g_strerror(errno));
        copied = FALSE;
    }

    if (copied && g_rename(tmp_path, to) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not back up %s: %s", from, g_strerror(errno));
        copied = FALSE;
    }

    if (!copied)
        g_unlink(tmp_path);

    return copied;
}

gboolean
clawt_write_file_atomic(const gchar  *path,
                        const gchar  *contents,
                        gssize        length,
                        gint          mode,
                        gboolean      keep_backup,
                        GError      **error)
{
    g_autofree gchar *expanded = NULL;
    g_autofree gchar *tmp_path = NULL;
    g_autofree gchar *backup_path = NULL;
    gsize to_write;
    gint fd;
    gint saved;

    g_return_val_if_fail(path != NULL, FALSE);
    g_return_val_if_fail(contents != NULL, FALSE);

    expanded = clawt_expand_path(path);
    to_write = (length < 0) ? strlen(contents) : (gsize)length;

    /*
     * The previous name was path.tmp-<pid>. The daemon and a worker
     * share a pid, so two writers of the same file used one temporary
     * and one of them lost. g_mkstemp picks a name nothing else has.
     * g_file_set_contents is not used here: it would rename through a
     * second temporary, and the render-queue land hook keys off that
     * rename in write_temporary().
     */
    tmp_path = g_strdup_printf("%s.tmp-XXXXXX", expanded);
    fd = g_mkstemp(tmp_path);

    if (fd < 0) {
        saved = errno;
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not create %s: %s", expanded, g_strerror(saved));
        return FALSE;
    }

    if (fchmod(fd, (mode_t)mode) != 0) {
        saved = errno;
        close(fd);
        g_unlink(tmp_path);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not set mode %o on %s: %s",
                    (guint)mode, tmp_path, g_strerror(saved));
        return FALSE;
    }

    if (to_write > 0 &&
        !write_fd_all(fd, contents, to_write, tmp_path, error)) {
        close(fd);
        g_unlink(tmp_path);
        return FALSE;
    }

    /*
     * No fsync(). The temporary this replaces was written with
     * g_file_set_contents(), which does not sync a file that did not
     * exist before, so this keeps the durability callers already had.
     * Several callers still write on the daemon's main loop, and a
     * flush there blocks every request behind it.
     */
    if (close(fd) != 0) {
        saved = errno;
        g_unlink(tmp_path);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not write %s: %s", tmp_path, g_strerror(saved));
        return FALSE;
    }

    /*
     * The backup is a copy, so the original is never away from its name:
     * it used to be renamed to the backup's, and a daemon killed before
     * the next line left no config at all, which the next start reads as
     * a fresh, empty fleet.  Keeping only one generation is deliberate:
     * this is a safety net for "the daemon rewrote my config and I want
     * the old one", not a version history.
     *
     * Something that is not a regular file -- a link, above all -- is
     * moved aside as it is rather than read through.
     */
    if (keep_backup && g_file_test(expanded, G_FILE_TEST_EXISTS)) {
        g_autofree gchar *kept = g_strdup_printf("%s.bak", expanded);
        struct stat st;

        if (lstat(expanded, &st) == 0 && S_ISREG(st.st_mode)) {
            if (!copy_backup(expanded, kept, error)) {
                g_unlink(tmp_path);
                return FALSE;
            }
        } else if (g_rename(expanded, kept) == 0) {
            backup_path = g_steal_pointer(&kept);
        } else {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "could not back up %s: %s",
                        expanded, g_strerror(errno));
            g_unlink(tmp_path);
            return FALSE;
        }
    }

    if (g_rename(tmp_path, expanded) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not replace %s: %s", expanded, g_strerror(errno));
        g_unlink(tmp_path);

        /* Put the original back rather than leaving nothing at all. */
        if (backup_path != NULL)
            g_rename(backup_path, expanded);

        return FALSE;
    }

    return TRUE;
}

/*
 * The contents in a temporary beside @expanded, with @mode set: the
 * first half of every write below.  Returns the temporary's path.
 */
static gchar *
write_temporary(const gchar *expanded, const gchar *contents, gsize length,
                gint mode, GError **error)
{
    g_autofree gchar *tmp_path = NULL;
    gint fd;
    gint saved;

    /*
     * The empty file from g_mkstemp is replaced by g_file_set_contents,
     * which renames onto a name containing ".tmp-". The render-queue
     * land hook recognises that rename. A direct write here would not.
     */
    tmp_path = g_strdup_printf("%s.tmp-XXXXXX", expanded);
    fd = g_mkstemp(tmp_path);

    if (fd < 0) {
        saved = errno;
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not create %s: %s", expanded, g_strerror(saved));
        return NULL;
    }

    if (close(fd) != 0) {
        saved = errno;
        g_unlink(tmp_path);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not create %s: %s", expanded, g_strerror(saved));
        return NULL;
    }

    if (!g_file_set_contents(tmp_path, contents, (gssize)length, error)) {
        g_prefix_error(error, "writing %s: ", tmp_path);
        g_unlink(tmp_path);
        return NULL;
    }

    if (g_chmod(tmp_path, mode) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not set mode %o on %s: %s",
                    (guint)mode, tmp_path, g_strerror(errno));
        g_unlink(tmp_path);
        return NULL;
    }

    return (gchar *)g_steal_pointer(&tmp_path);
}

/*
 * open(O_CREAT|O_EXCL) and write: for a file system that refuses hard
 * links.  Never replaces, but a reader can see the file part-written.
 */
static gboolean
create_exclusive_open(const gchar *expanded, const gchar *contents,
                      gsize length, gint mode, GError **error)
{
    gint fd;
    gsize done = 0;
    gint saved;

    fd = g_open(expanded, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) {
        saved = errno;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
                    "could not create %s: %s", expanded, g_strerror(saved));
        return FALSE;
    }

    while (done < length) {
        gssize n = write(fd, contents + done, length - done);

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            saved = errno;
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "could not write %s: %s", expanded,
                        g_strerror(saved));
            close(fd);
            g_unlink(expanded);
            return FALSE;
        }
        done += (gsize)n;
    }

    if (close(fd) != 0) {
        saved = errno;
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not write %s: %s", expanded, g_strerror(saved));
        g_unlink(expanded);
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_create_file_exclusive(const gchar  *path,
                            const gchar  *contents,
                            gssize        length,
                            gint          mode,
                            GError      **error)
{
    g_autofree gchar *expanded = NULL;
    g_autofree gchar *tmp_path = NULL;
    gsize to_write;
    gint saved;

    g_return_val_if_fail(path != NULL, FALSE);
    g_return_val_if_fail(contents != NULL, FALSE);

    expanded = clawt_expand_path(path);
    to_write = (length < 0) ? strlen(contents) : (gsize)length;

    /* Cheap and common: nothing to write, and no temporary to make. */
    if (g_file_test(expanded, G_FILE_TEST_EXISTS)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                    "%s already exists", expanded);
        return FALSE;
    }

    tmp_path = write_temporary(expanded, contents, to_write, mode, error);
    if (tmp_path == NULL)
        return FALSE;

    /*
     * link(2), not rename(2): rename replaces whatever is at the name,
     * link refuses it.  That refusal is the whole point -- a file that
     * appeared since the check above is somebody's, and is left alone.
     */
    if (link(tmp_path, expanded) == 0) {
        g_unlink(tmp_path);
        return TRUE;
    }

    saved = errno;
    g_unlink(tmp_path);

    if (saved == EEXIST) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                    "%s already exists", expanded);
        return FALSE;
    }

    if (saved == EPERM || saved == EOPNOTSUPP || saved == ENOSYS ||
        saved == EMLINK)
        return create_exclusive_open(expanded, contents, to_write, mode,
                                     error);

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                "could not create %s: %s", expanded, g_strerror(saved));
    return FALSE;
}

gboolean
clawt_replace_file_if_unchanged(const gchar  *path,
                                const gchar  *expected,
                                const gchar  *contents,
                                gssize        length,
                                gint          mode,
                                GError      **error)
{
    g_autofree gchar *expanded = NULL;
    g_autofree gchar *tmp_path = NULL;
    g_autofree gchar *now = NULL;
    gsize to_write;

    g_return_val_if_fail(path != NULL, FALSE);
    g_return_val_if_fail(contents != NULL, FALSE);

    if (expected == NULL)
        return clawt_create_file_exclusive(path, contents, length, mode,
                                           error);

    expanded = clawt_expand_path(path);
    to_write = (length < 0) ? strlen(contents) : (gsize)length;

    tmp_path = write_temporary(expanded, contents, to_write, mode, error);
    if (tmp_path == NULL)
        return FALSE;

    /*
     * Read again as late as possible: after the new contents are on disk,
     * immediately before the rename.  Anything that changed the file
     * since the caller read it -- a person, an agent -- wins.
     */
    if (!g_file_get_contents(expanded, &now, NULL, NULL) ||
        strcmp(now, expected) != 0) {
        g_unlink(tmp_path);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
                    "%s changed while it was being rewritten; left as it is",
                    expanded);
        return FALSE;
    }

    if (g_rename(tmp_path, expanded) != 0) {
        gint saved = errno;

        g_unlink(tmp_path);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not replace %s: %s", expanded, g_strerror(saved));
        return FALSE;
    }

    return TRUE;
}

gchar *
clawt_generate_id(const gchar *prefix)
{
    static const gchar alphabet[] = "0123456789abcdefghjkmnpqrstvwxyz";
    gint64 now_ms = g_get_real_time() / 1000;
    gchar timestamp[11];
    gchar random_part[11];
    gint i;

    /* 50 bits of timestamp, most significant first, so ids sort by time. */
    for (i = 9; i >= 0; i--) {
        timestamp[i] = alphabet[now_ms & 0x1f];
        now_ms >>= 5;
    }
    timestamp[10] = '\0';

    for (i = 0; i < 10; i++)
        random_part[i] = alphabet[g_random_int_range(0, 32)];
    random_part[10] = '\0';

    if (prefix != NULL)
        return g_strdup_printf("%s-%s%s", prefix, timestamp, random_part);

    return g_strdup_printf("%s%s", timestamp, random_part);
}

gint64
clawt_id_get_time_ms(const gchar *id)
{
    static const gchar alphabet[] = "0123456789abcdefghjkmnpqrstvwxyz";
    const gchar *stamp;
    gint64 ms = 0;
    gint i;

    if (id == NULL)
        return -1;

    /*
     * After the prefix's dash, when there is one.  A prefix is a short
     * word chosen by the caller and never contains a dash of its own in
     * practice, but the last dash is used so that a prefix which did
     * would still read the stamp rather than part of itself.
     */
    stamp = strrchr(id, '-');
    stamp = (stamp != NULL) ? stamp + 1 : id;

    /* Ten stamp characters and ten random ones, as generated above. */
    if (strlen(stamp) != 20)
        return -1;

    for (i = 0; i < 10; i++) {
        const gchar *at = strchr(alphabet, stamp[i]);

        if (stamp[i] == '\0' || at == NULL)
            return -1;

        ms = (ms << 5) | (gint64)(at - alphabet);
    }

    return ms;
}

/*
 * Resolves a path as far as it exists.
 *
 * realpath() fails outright on a path whose last component does not exist
 * yet, which is most write targets.  Resolving the deepest existing parent
 * and re-appending the rest gives the same protection for a file about to
 * be created: the symlinks and ".." in the parents are still collapsed.
 */

/* Whether @remainder has a "." or ".." component. */
static gboolean
remainder_has_dots(const gchar *remainder)
{
    g_auto(GStrv) parts = g_strsplit(remainder, "/", -1);
    gsize i;

    for (i = 0; parts[i] != NULL; i++) {
        if (g_strcmp0(parts[i], ".") == 0 || g_strcmp0(parts[i], "..") == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * clawt_canonicalize_missing() on a path taken exactly as it is spelled.
 *
 * A name read from a directory is a name, not something somebody wrote
 * in a configuration: an entry called "$HOME" is that entry, and
 * expanding it names a different file altogether.
 */
static gchar *
canonicalize_literal(const gchar *path)
{
    g_autofree gchar *expanded = g_strdup(path);

    /*
     * A trailing separator names the same directory.  Left on, a missing
     * "a/dir/" was taken apart as dirname "a/dir" and basename "dir" and
     * came back "a/dir/dir" (VENTURE #876: `cp x agent:.../exchange/me/`).
     */
    {
        gsize length = strlen(expanded);

        while (length > 1 && expanded[length - 1] == G_DIR_SEPARATOR)
            expanded[--length] = '\0';
    }

    g_autofree gchar *remainder = NULL;
    g_autofree gchar *current = g_strdup(expanded);

    while (TRUE) {
        gchar *real = realpath(current, NULL);
        g_autofree gchar *parent = NULL;
        g_autofree gchar *base = NULL;

        if (real != NULL) {
            gchar *joined = (remainder != NULL)
                            ? g_build_filename(real, remainder, NULL)
                            : g_strdup(real);
            free(real);

            /*
             * The ".." in the part that does not exist has to be resolved
             * too (VENTURE #740).  Re-appended as it stood,
             * "<ws>/new/../../../x" came back as "<ws>/new/../../../x" --
             * which every containment test read as inside the workspace
             * by its prefix, and the kernel resolved to three levels
             * above it.  Nothing below the first missing component
             * exists, so it can hold no symlink and ".." there is exactly
             * its text: collapse it lexically against the resolved
             * parent, and resolve the result again, because climbing out
             * of the missing part lands back among directories that do
             * exist and may be links.  The second pass has no ".." left,
             * so it does not come back here.
             */
            if (remainder != NULL && remainder_has_dots(remainder)) {
                g_autofree gchar *lexical =
                    clawt_normalize_path_lexically(joined);

                g_free(joined);
                return canonicalize_literal(lexical);
            }

            return joined;
        }

        parent = g_path_get_dirname(current);
        base = g_path_get_basename(current);

        /*
         * Reached the top without resolving anything.  Collapsed by text,
         * so a path nothing here could resolve still never hands back a
         * ".." for a prefix comparison to misread.
         */
        if (g_strcmp0(parent, current) == 0)
            return clawt_normalize_path_lexically(expanded);

        {
            gchar *longer = (remainder != NULL)
                            ? g_build_filename(base, remainder, NULL)
                            : g_strdup(base);

            g_free(remainder);
            remainder = longer;
        }

        g_free(current);
        current = g_strdup(parent);
    }
}

gchar *
clawt_canonicalize_missing(const gchar *path)
{
    g_autofree gchar *expanded = NULL;

    /*
     * NULL in, NULL out.  A sandbox with no root is legitimate --
     * confine: none has nothing to pin -- and callers pass the root
     * straight through.
     */
    if (path == NULL)
        return NULL;

    expanded = clawt_expand_path(path);

    return canonicalize_literal(expanded);
}

gchar *
clawt_normalize_path_lexically(const gchar *path)
{
    g_auto(GStrv) parts = NULL;
    g_autoptr(GPtrArray) kept = NULL;
    g_autoptr(GString) out = NULL;
    gboolean absolute;
    gsize i;

    if (path == NULL)
        return NULL;

    absolute = (path[0] == '/');
    parts = g_strsplit(path, "/", -1);
    kept = g_ptr_array_new();

    for (i = 0; parts[i] != NULL; i++) {
        /* "" comes from a leading, trailing or doubled separator. */
        if (parts[i][0] == '\0' || g_strcmp0(parts[i], ".") == 0)
            continue;

        if (g_strcmp0(parts[i], "..") != 0) {
            g_ptr_array_add(kept, parts[i]);
            continue;
        }

        /*
         * Pop, unless there is nothing to pop against.  For an absolute
         * path that means dropping it outright, which is what the kernel
         * does with "/.." -- the root is its own parent.  For a relative
         * one it is kept, because a caller comparing it against a root
         * has to be able to see that it escapes.
         */
        if (kept->len > 0 &&
            g_strcmp0(g_ptr_array_index(kept, kept->len - 1), "..") != 0) {
            g_ptr_array_remove_index(kept, kept->len - 1);
        } else if (!absolute) {
            g_ptr_array_add(kept, parts[i]);
        }
    }

    out = g_string_new(NULL);

    for (i = 0; i < kept->len; i++) {
        if (out->len > 0 || absolute)
            g_string_append_c(out, '/');

        g_string_append(out, (const gchar *)g_ptr_array_index(kept, i));
    }

    /*
     * An absolute path that cancelled down to nothing is the root, and a
     * relative one that did is the current directory.  Returning "" for
     * either would make every containment test against it succeed.
     */
    if (out->len == 0)
        g_string_append(out, absolute ? "/" : ".");

    return g_string_free(g_steal_pointer(&out), FALSE);
}

gboolean
clawt_path_is_within(const gchar *path, const gchar *root)
{
    gsize root_length;

    if (path == NULL || root == NULL)
        return FALSE;

    root_length = strlen(root);

    if (!g_str_has_prefix(path, root))
        return FALSE;

    /*
     * A prefix match is not enough: "/home/zach/srcevil" starts with
     * "/home/zach/src" and is a different directory entirely.  The next
     * character has to be a separator, or the strings have to be equal.
     */
    return path[root_length] == '\0' || path[root_length] == '/' ||
           (root_length > 0 && root[root_length - 1] == '/');
}


/*
 * Variables a child always needs, whatever else it is given.
 */
static const gchar *const passthrough_env[] = {
    "PATH", "HOME", "USER", "LOGNAME", "SHELL", "LANG", "TERM", "TZ",
    "XDG_RUNTIME_DIR", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME",
    NULL
};

GSource *
clawt_timeout_add_seconds(guint interval, GSourceFunc function,
                          gpointer data)
{
    return clawt_timeout_add_seconds_full(interval, function, data, NULL);
}

GSource *
clawt_timeout_add_seconds_full(guint          interval,
                               GSourceFunc    function,
                               gpointer       data,
                               GDestroyNotify notify)
{
    GSource *source = g_timeout_source_new_seconds(interval);
    /*
     * Read here, in the function that attaches the source, rather than
     * taken as an argument.  Naming the context at the call site has
     * been got wrong five times in this tree; asking for it where the
     * attach happens cannot be got wrong at all.
     */
    GMainContext *context = g_main_context_get_thread_default();

    g_source_set_callback(source, function, data, notify);
    g_source_attach(source, context);

    return source;
}

const gchar *
clawt_cli_path_variable(const gchar *provider)
{
    static const struct {
        const gchar *provider;
        const gchar *variable;
    } table[] = {
        { "codex-cli",   "CODEX_PATH" },
        { "claude-code", "CLAUDE_CODE_PATH" },
        { "claude-tmux", "CLAUDE_CODE_PATH" },
        { "grok-build",  "GROK_PATH" },
        { "opencode",    "OPENCODE_PATH" },
        { "antigravity", "AGY_PATH" },
        { "cursor",      "CURSOR_AGENT_PATH" },
    };
    gsize i;

    for (i = 0; provider != NULL && i < G_N_ELEMENTS(table); i++)
        if (g_strcmp0(table[i].provider, provider) == 0)
            return table[i].variable;

    return NULL;
}

static GStrv cli_search_dirs = NULL;

void
clawt_set_cli_search_dirs(const gchar * const *dirs)
{
    g_clear_pointer(&cli_search_dirs, g_strfreev);
    if (dirs != NULL)
        cli_search_dirs = g_strdupv((gchar **)dirs);
}

/* @dir/@name when it is an executable file. */
static gchar *
cli_in(const gchar *dir, const gchar *name)
{
    g_autofree gchar *candidate = g_build_filename(dir, name, NULL);

    if (g_file_test(candidate, G_FILE_TEST_IS_EXECUTABLE) &&
        !g_file_test(candidate, G_FILE_TEST_IS_DIR))
        return g_steal_pointer(&candidate);

    return NULL;
}

gchar *
clawt_find_cli(const gchar *name)
{
    const gchar *home = g_get_home_dir();
    g_autofree gchar *local = g_build_filename(home, ".local", "bin", NULL);
    g_autofree gchar *npm_global = g_build_filename(home, ".npm-global",
                                                    "bin", NULL);
    g_autofree gchar *npm_xdg = g_build_filename(home, ".local", "share",
                                                 "npm", "bin", NULL);
    const gchar *defaults[] = { local, npm_global, npm_xdg, "/usr/local/bin",
                                NULL };
    gchar *found;
    guint i;

    g_return_val_if_fail(name != NULL, NULL);

    if (cli_search_dirs != NULL) {
        for (i = 0; cli_search_dirs[i] != NULL; i++)
            if ((found = cli_in(cli_search_dirs[i], name)) != NULL)
                return found;
        return NULL;
    }

    found = g_find_program_in_path(name);
    if (found != NULL)
        return found;

    for (i = 0; defaults[i] != NULL; i++)
        if ((found = cli_in(defaults[i], name)) != NULL)
            return found;

    return NULL;
}

/* This installation's bin directory, and its clawtilla (VENTURE #220). */
static gchar *own_bindir = NULL;
static gchar *own_cli = NULL;

void
clawt_set_own_bindir(const gchar *bindir)
{
    g_autofree gchar *cli = NULL;

    g_clear_pointer(&own_bindir, g_free);
    g_clear_pointer(&own_cli, g_free);

    if (bindir == NULL || *bindir == '\0')
        return;

    own_bindir = g_strdup(bindir);
    cli = g_build_filename(bindir, "clawtilla", NULL);
    if (g_file_test(cli, G_FILE_TEST_IS_EXECUTABLE) &&
        !g_file_test(cli, G_FILE_TEST_IS_DIR))
        own_cli = g_steal_pointer(&cli);
}

const gchar *
clawt_get_own_bindir(void)
{
    return own_bindir;
}

/* @path with own_bindir first, unless one of its entries already is it. */
static gchar *
path_with_own_bindir(const gchar *path)
{
    g_auto(GStrv) parts = NULL;
    guint i;

    if (own_bindir == NULL)
        return g_strdup(path);
    if (path == NULL || *path == '\0')
        return g_strdup(own_bindir);

    parts = g_strsplit(path, ":", -1);
    for (i = 0; parts[i] != NULL; i++)
        if (g_strcmp0(parts[i], own_bindir) == 0)
            return g_strdup(path);

    return g_strconcat(own_bindir, ":", path, NULL);
}

GStrv
clawt_build_child_environment(GHashTable *extra)
{
    g_autoptr(GPtrArray) out = g_ptr_array_new();
    gsize i;

    for (i = 0; passthrough_env[i] != NULL; i++) {
        const gchar *value = g_getenv(passthrough_env[i]);
        g_autofree gchar *with_bindir = NULL;

        /*
         * A name in @extra replaces the allowlisted one rather than
         * following it.  Both used to be written, and the first copy is
         * the one getenv() finds -- so an agent's own `env:` naming
         * XDG_CONFIG_HOME, or a browser session pointing XDG_DATA_HOME at
         * its private profile, was silently the daemon's value instead.
         */
        if (extra != NULL && g_hash_table_contains(extra, passthrough_env[i]))
            continue;

        /*
         * The daemon's own bin directory first (VENTURE #220): a child
         * told to run `clawtilla` finds this installation's, however
         * the daemon's own PATH was set.
         */
        if (g_strcmp0(passthrough_env[i], "PATH") == 0 &&
            own_bindir != NULL) {
            with_bindir = path_with_own_bindir(value);
            value = with_bindir;
        }

        if (value != NULL)
            g_ptr_array_add(out, g_strdup_printf("%s=%s",
                                                 passthrough_env[i], value));
    }

    if (extra != NULL) {
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        g_hash_table_iter_init(&iter, extra);

        while (g_hash_table_iter_next(&iter, &key, &value)) {
            /* An agent's own PATH gets the directory as well. */
            if (g_strcmp0((const gchar *)key, "PATH") == 0 &&
                own_bindir != NULL) {
                g_autofree gchar *with_bindir =
                    path_with_own_bindir((const gchar *)value);

                g_ptr_array_add(out, g_strdup_printf("PATH=%s", with_bindir));
                continue;
            }
            g_ptr_array_add(out, g_strdup_printf("%s=%s", (const gchar *)key,
                                                 (const gchar *)value));
        }
    }

    if (own_cli != NULL &&
        (extra == NULL || !g_hash_table_contains(extra, "CLAWTILLA_BIN")))
        g_ptr_array_add(out, g_strdup_printf("CLAWTILLA_BIN=%s", own_cli));

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

gboolean
clawt_remove_stale_socket(const gchar *path, GError **error)
{
    g_autoptr(GSocket) probe = NULL;
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GError) refused = NULL;
    struct stat st;

    g_return_val_if_fail(path != NULL, FALSE);

    if (lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode))
        return TRUE;

    probe = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
                         G_SOCKET_PROTOCOL_DEFAULT, error);
    if (probe == NULL)
        return FALSE;

    address = g_unix_socket_address_new(path);

    if (g_socket_connect(probe, address, NULL, &refused)) {
        g_socket_close(probe, NULL);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "something is already listening on %s", path);
        return FALSE;
    }

    if (!g_error_matches(refused, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not tell whether %s is in use: %s", path,
                    refused->message);
        return FALSE;
    }

    if (g_unlink(path) != 0 && errno != ENOENT) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not remove the stale socket %s: %s", path,
                    g_strerror(errno));
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_check_socket_path(const gchar *path, GError **error)
{
    gsize length;

    g_return_val_if_fail(path != NULL, FALSE);

    length = strlen(path);

    if (length <= CLAWT_MAX_SOCKET_PATH)
        return TRUE;

    /*
     * Refused here, with the number, rather than letting the bind go
     * ahead.  An over-long path does not fail at bind time -- the socket
     * simply is not created where it was asked for, and the first sign is
     * an unrelated ENOENT further down.
     */
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                "the socket path is %u bytes; the kernel accepts at most "
                "%d. Put it somewhere shorter, such as under "
                "$XDG_RUNTIME_DIR: %s",
                (guint)length, CLAWT_MAX_SOCKET_PATH, path);

    return FALSE;
}

gchar *
clawt_generate_token(GError **error)
{
    guchar bytes[32];
    gchar *out;
    gsize i;
    FILE *pool;
    gsize got;

    /*
     * Read straight from the kernel pool rather than going through any
     * userspace generator: this value is what stops one local process
     * claiming another agent's identity.
     */
    pool = fopen("/dev/urandom", "rb");
    if (pool == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not open /dev/urandom: %s", g_strerror(errno));
        return NULL;
    }

    got = fread(bytes, 1, sizeof(bytes), pool);
    fclose(pool);

    if (got != sizeof(bytes)) {
        /*
         * A short read is refused rather than padded.  Quietly using
         * fewer random bytes than intended is the exact failure mode that
         * makes a token look strong while being weak.
         */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "short read from /dev/urandom: wanted %u bytes, got %u",
                    (guint)sizeof(bytes), (guint)got);
        return NULL;
    }

    out = g_malloc(sizeof(bytes) * 2 + 1);

    for (i = 0; i < sizeof(bytes); i++)
        g_snprintf(out + (i * 2), 3, "%02x", bytes[i]);

    return out;
}

gboolean
clawt_secure_equals(const gchar *a, const gchar *b)
{
    gsize len_a;
    gsize len_b;
    gsize i;
    /*
     * volatile so the accumulation survives -O2.  A compiler that can
     * prove the result is only read at the end is entitled to rewrite
     * the loop into the early return this function exists to avoid.
     */
    volatile guchar diff = 0;

    /*
     * A missing value is never equal, not even to another missing one.
     * The alternative -- NULL == NULL -- would mean a trigger with no
     * secret authenticated a delivery that sent no signature, which is
     * the one case that must stay a refusal.
     */
    if (a == NULL || b == NULL)
        return FALSE;

    len_a = strlen(a);
    len_b = strlen(b);

    /*
     * Folded in rather than returned on.  Comparing the lengths first
     * would answer "how long is the secret" in constant time, which is
     * the first thing worth knowing about it.
     */
    diff = (guchar)((len_a ^ len_b) | ((len_a ^ len_b) >> 8) |
                    ((len_a ^ len_b) >> 16));

    /*
     * Every byte of the longer string is read, and the shorter one is
     * indexed modulo its own length so the read stays in bounds without
     * a branch that depends on which ran out.
     */
    for (i = 0; i < MAX(len_a, len_b); i++) {
        guchar ca = (len_a > 0) ? (guchar)a[i % len_a] : 0;
        guchar cb = (len_b > 0) ? (guchar)b[i % len_b] : 0;

        diff |= (guchar)(ca ^ cb);
    }

    return diff == 0;
}

gchar *
clawt_fts5_phrase(const gchar *query, GError **error)
{
    g_auto(GStrv) parts = NULL;
    g_autofree gchar *escaped = NULL;
    const gchar *p;
    gboolean has_token = FALSE;

    if (query == NULL || *query == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "there is nothing to search for");
        return NULL;
    }

    /*
     * Whether the query has anything an FTS5 tokenizer would keep.
     *
     * The unicode61 tokenizer keeps letters and digits and drops
     * everything else, so a query of pure punctuation quotes into a
     * phrase with no terms in it -- which matches nothing, silently,
     * and reads as an empty store.  Checked against g_unichar_isalnum()
     * rather than ASCII, because a search in any other script is a
     * search.
     */
    for (p = query; *p != '\0'; p = g_utf8_next_char(p)) {
        if (g_unichar_isalnum(g_utf8_get_char(p))) {
            has_token = TRUE;
            break;
        }
    }

    if (!has_token) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' has no letters or digits in it, so there is "
                    "nothing to match", query);
        return NULL;
    }

    parts = g_strsplit(query, "\"", -1);
    escaped = g_strjoinv("\"\"", parts);

    return g_strdup_printf("\"%s\"", escaped);
}

gchar *
clawt_utf8_truncate(const gchar *text, gsize max_bytes, gboolean from_end)
{
    gsize length;
    const gchar *start;
    const gchar *end;

    if (text == NULL)
        return NULL;

    length = strlen(text);

    if (length <= max_bytes || max_bytes == 0)
        return (max_bytes == 0) ? g_strdup("") : g_strdup(text);

    if (from_end) {
        start = text + (length - max_bytes);

        /*
         * Forwards, never backwards.  Moving the start back to the
         * previous boundary would put the whole character back and take
         * the result *over* budget, which is exactly what a budget is
         * for.  g_utf8_find_next_char() from a continuation byte lands
         * on the next lead byte, which is the first whole character
         * inside the allowance.
         */
        if ((*start & 0xC0) == 0x80)
            start = g_utf8_find_next_char(start, text + length);

        return g_strdup(start != NULL ? start : "");
    }

    end = text + max_bytes;

    /*
     * And backwards at the other end, for the same reason: the cut has
     * to land on a boundary at or before the budget, so a character
     * straddling it is dropped rather than halved.
     */
    while (end > text && (*end & 0xC0) == 0x80)
        end--;

    return g_strndup(text, (gsize)(end - text));
}

/*
 * What a text becomes when a pattern could not be run over it.  A
 * redactor that keeps the text it could not check has made the one
 * mistake it exists to prevent, so it keeps nothing.
 */
#define REDACT_UNCHECKED \
    "[REDACTED: this text could not be checked for secrets]"

/* The words that name how a credential is presented, not what it is. */
#define REDACT_SCHEMES \
    "bearer|basic|digest|token|negotiate|api-?key|bot"

/*
 * The first character of @text that has no place in it, or 0: a control
 * character (C0, DEL, C1) or a Unicode line or paragraph separator.  Tabs
 * and line breaks are @prose's to have, and a carriage return only as
 * half of a CRLF, which is what a browser's text area sends.
 */
static gunichar
stray_character(const gchar *text, gboolean prose)
{
    const gchar *at;

    for (at = text; *at != '\0'; at = g_utf8_next_char(at)) {
        gunichar c = g_utf8_get_char(at);

        if (prose && (c == '\t' || c == '\n' ||
                      (c == '\r' && at[1] == '\n')))
            continue;

        if (c < 0x20 || (c >= 0x7f && c < 0xa0) || c == 0x2028 || c == 0x2029)
            return c;
    }

    return 0;
}

static gboolean
check_text(const gchar *what, const gchar *text, gboolean prose,
           GError **error)
{
    gunichar c;

    if (text == NULL)
        return TRUE;

    if (!g_utf8_validate(text, -1, NULL)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "%s is not valid UTF-8 text", what);
        return FALSE;
    }

    c = stray_character(text, prose);
    if (c == 0)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                (c == '\n' || c == '\r') && !prose
                    ? "%s must be one line: it has a line break (U+%04X) in it"
                    : "%s has a character with no place in it (U+%04X, a "
                      "control character or line separator); take it out and "
                      "try again",
                what, (guint)c);
    return FALSE;
}

gboolean
clawt_check_line(const gchar *what, const gchar *text, GError **error)
{
    g_return_val_if_fail(what != NULL, FALSE);

    return check_text(what, text, FALSE, error);
}

gboolean
clawt_check_prose(const gchar *what, const gchar *text, GError **error)
{
    g_return_val_if_fail(what != NULL, FALSE);

    return check_text(what, text, TRUE, error);
}

/*
 * A flag that carries a password for one program and something else for
 * the next.  The program is looked for by follow_command() and not by the
 * pattern: one that looked back for it from every place cost 512 steps a
 * byte, which on a few megabytes held the daemon's loop for seconds.
 */
typedef enum {
    REDACT_ANYWHERE,
    REDACT_NOT_CONTAINER,       /* -u of `docker run` is user:group */
    REDACT_MYSQL,               /* -pPASSWORD */
    REDACT_SSHPASS              /* -p PASSWORD */
} RedactWhere;

/* One shape of secret, and what is left where it was found. */
typedef struct {
    GRegex      *regex;
    gboolean     keeps_prefix;  /* its first group stays */
    const gchar *kind;          /* what an approval calls it */
    RedactWhere  where;
    gboolean     approval_only;
} RedactShape;

static void
add_shape(GArray *shapes, const gchar *pattern, gboolean keeps_prefix,
          const gchar *kind, RedactWhere where, gboolean approval_only)
{
    g_autoptr(GError) error = NULL;
    RedactShape shape;

    shape.keeps_prefix = keeps_prefix;
    shape.kind = kind;
    shape.where = where;
    shape.approval_only = approval_only;
    shape.regex = g_regex_new(pattern, G_REGEX_OPTIMIZE, 0, &error);

    /* The patterns are ours, so one that does not compile is a bug here. */
    if (shape.regex == NULL)
        g_error("redaction: %s", error->message);

    g_array_append_val(shapes, shape);
}

/*
 * Every shape clawt_redact_secrets() looks for, in the order it applies
 * them.  Compiled once: it was done per call, which was nearly the whole
 * of its cost -- 95 us for a one-letter value -- on a function that runs
 * for every field of every event, on the daemon's loop.  A GRegex may be
 * matched from any thread.
 */
static const GArray *
redact_shapes(void)
{
    /*
     * Three shapes are matched.  Assignments name the thing being assigned,
     * which is how a key usually appears in a log line or a command; the
     * standalone patterns catch tokens that were pasted on their own, where
     * there is no key to go by and the shape is all there is; and the
     * prefixed patterns catch the ones an HTTP header introduces, where
     * the name and the value have nothing between them an assignment
     * would recognise.
     */
    /*
     * The last three are environment names that say what they hold
     * without being one of the words above (VENTURE #178): SMTP_PASS,
     * DB_PW, STRIPE_KEY.  Each is anchored so that a word merely
     * containing it is not a key -- "bypass", "compass", "keyboard".
     */
    static const struct {
        const gchar *key;
        const gchar *kind;
    } assignment_keys[] = {
        { "api[_-]?key", "API key" },
        { "secret", "secret" },
        { "token", "token" },
        { "password", "password" },
        { "passwd", "password" },
        { "auth", "credential" },
        { "credential", "credential" },
        { "bearer", "bearer token" },
        { "access[_-]?key", "access key" },
        { "private[_-]?key", "private key" },
        { "(?<![a-z])pass(?:phrase)?(?![a-z])", "password" },
        { "(?<![a-z])pw(?![a-z])", "password" },
        /* not what a table is sorted, joined or split by */
        { "(?<=[_-])(?<!sort[_-]|foreign[_-]|primary[_-]|partition[_-]|"
          "group[_-]|order[_-]|cache[_-]|index[_-]|unique[_-]|composite[_-]|"
          "routing[_-]|public[_-])key(?![a-z])", "key" }
    };
    /*
     * Each of these is matched only where a token can start (the loop
     * below adds a look-behind): every task id is `task-` and twenty
     * letters and digits, so an unanchored `sk-[A-Za-z0-9]{20,}` read
     * each one as a key and turned it into "ta[REDACTED]".
     */
    static const gchar *standalone[] = {
        "sk-ant-[A-Za-z0-9_-]{16,}",
        "sk-[A-Za-z0-9]{20,}",
        /*
         * OpenAI's keys have carried their kind since 2024, OpenRouter's
         * always have, and the hyphen after it stopped the pattern above
         * dead.  A kind nobody has listed counts when what follows soon
         * holds an unbroken sixteen with a digit among them, which a key
         * does and a branch or a package (`sk-fix-authentication-...`)
         * does not.
         */
        "sk-(?:proj|svcacct|admin|None|or-v[0-9]+)-[A-Za-z0-9_-]{16,}",
        "sk-(?:[A-Za-z0-9]{1,12}-){1,3}(?=[A-Za-z]{0,64}[0-9])"
        "[A-Za-z0-9]{16}[A-Za-z0-9_-]*",
        /* Stripe; ElevenLabs */
        "[srp]k_(?:live|test)_[A-Za-z0-9]{16,}",
        "sk_[0-9a-f]{40,}",
        "whsec_[A-Za-z0-9+/=]{20,}",
        "xai-(?:token-)?[A-Za-z0-9]{20,}",
        "gsk_[A-Za-z0-9]{20,}",
        "csk-[A-Za-z0-9]{32,}",
        "fw_(?=[A-Za-z]{0,64}[0-9])[A-Za-z0-9]{20,}",
        "nvapi-[A-Za-z0-9_-]{32,}",
        "tvly-(?:[a-z]{2,8}-)?[A-Za-z0-9]{20,}",
        "hf_[A-Za-z0-9]{20,}",
        "r8_[A-Za-z0-9]{20,}",
        "pplx-[A-Za-z0-9]{20,}",
        "crsr_[A-Za-z0-9_-]{20,}",
        "npm_[A-Za-z0-9]{30,}",
        "pypi-[A-Za-z0-9_-]{40,}",
        "dckr_pat_[A-Za-z0-9_-]{20,}",
        "tskey-[a-z]{2,16}-[A-Za-z0-9-]{16,}",
        "gh[pousr]_[A-Za-z0-9]{20,}",
        "github_pat_[A-Za-z0-9_]{20,}",
        "gl(?:pat|rt|ptt|soat|feat|cbt|dt|ft|imt|oat)-[A-Za-z0-9_-]{16,}",
        "xox[abeoprs]-[A-Za-z0-9-]{10,}",
        "xapp-[A-Za-z0-9-]{10,}",
        /* Google: an API key, two of its newer ones, an OAuth secret */
        "AIza[A-Za-z0-9_-]{30,}",
        "AQ\\.[A-Za-z0-9_-]{30,}",
        "ya29\\.[A-Za-z0-9_.-]{20,}",
        "GOCSPX-[A-Za-z0-9_-]{20,}",
        "A(?:KIA|SIA)[A-Z0-9]{16}",
        "syt_[A-Za-z0-9_]{10,}",
        "SG\\.[A-Za-z0-9_-]{16,32}\\.[A-Za-z0-9_-]{16,}",
        "do[opr]_v1_[0-9a-f]{40,}",
        "shp(?:at|ca|pa|ss)_[0-9a-fA-F]{32,}",
        "lin_(?:api|oauth)_[A-Za-z0-9]{32,}",
        "ntn_[A-Za-z0-9]{40,}",
        "secret_[A-Za-z0-9]{43}(?![A-Za-z0-9])",
        "fig[dour]_[A-Za-z0-9_-]{36,}",
        "AT(?:ATT|CTT|BB|STT)[A-Za-z0-9][A-Za-z0-9_=-]{20,}",
        "hv[sbr]\\.[A-Za-z0-9_-]{24,}",
        "dapi[0-9a-f]{32}(?:-[0-9]+)?",
        "NR(?:AK|JS|II|AA)-[A-Za-z0-9]{20,}",
        "gl(?:sa|c)_[A-Za-z0-9+/=_-]{32,}",
        "dt0[a-z][0-9]{2}\\.[A-Z0-9]{24}\\.[A-Z0-9]{32,}",
        "cf[ua]t_[A-Za-z0-9_-]{32,}",
        "AGE-SECRET-KEY-(?:PQ-)?1[A-Z0-9]{40,}",
        /* Telegram's bots, and Discord's */
        "[0-9]{8,12}:A[A-Za-z0-9_-]{34}(?![A-Za-z0-9_-])",
        "[MNO][A-Za-z0-9_-]{22,28}\\.[A-Za-z0-9_-]{6}\\."
        "[A-Za-z0-9_-]{27,}",
        /* a JSON web token: two dotted parts that decode to `{"` ... */
        "eyJ[A-Za-z0-9_-]{8,4096}\\.eyJ[A-Za-z0-9_-]{8,8192}"
        "(?:\\.[A-Za-z0-9_-]{0,4096})?",
        /* ... and an encrypted one: five, whose second may be empty */
        "eyJ[A-Za-z0-9_-]{8,4096}\\.[A-Za-z0-9_-]{0,2048}\\."
        "[A-Za-z0-9_-]{8,64}\\.[A-Za-z0-9_-]{1,8192}\\.[A-Za-z0-9_-]{16,64}",
        NULL
    };
    /*
     * A credential does not always arrive in a "key = value" shape, and
     * the assignment patterns cannot see the one it arrives in most
     * often.  An HTTP header names the scheme and then the token with no
     * separator between them: after "auth" comes "orization" rather than
     * a colon, and after "bearer" comes a space.  So `Authorization:
     * Bearer <token>` -- which is how every connector, the venture
     * bridge and ntfy carry theirs, and what a libreclaw child writes
     * when it logs a request -- went through untouched.
     *
     * These carry their own prefix group and go through the same
     * "\1[REDACTED]" replacement, so the line stays readable: the header
     * name and the scheme are what makes the log line worth keeping.
     */
    /*
     * Every pattern here costs a bounded amount per position, because
     * the text can be megabytes long and this runs on the daemon's main
     * loop.  The URL one was `[a-z][a-z0-9+.-]*://` tried at every
     * offset: on a body of letters each try ran to the end of the text,
     * and past PCRE2's JIT limits (between 4 and 6 MB) the interpreter's
     * quadratic scan held the loop for minutes, past the watchdog
     * (VENTURE #444).  So a scheme starts only where a token can and is
     * at most 32 characters, a lazy scan is capped, and whitespace runs
     * are bounded.
     */
    static const struct {
        const gchar *pattern;
        const gchar *kind;
        RedactWhere  where;
        gboolean     approval_only;
    } prefixed[] = {
        { "((?i:(?:proxy-)?authorization)\\s{0,64}:\\s{0,64}"
          "(?i:" REDACT_SCHEMES ")?\\s{0,64})([^\\s\"',;)}]{8,})",
          "credential", REDACT_ANYWHERE, FALSE },
        { "((?i:bearer)\\s{1,64})([^\\s\"',;)}]{8,})",
          "bearer token", REDACT_ANYWHERE, FALSE },
        /*
         * A URL's password: `https://user:pass@host`, which a clone or a
         * fetch command carries whole.  The scheme, the user and the
         * host stay; only what is between the colon and the @ goes.  It
         * may hold a slash; a port before a path that has an @ in it is
         * not one.
         */
        { "((?<![A-Za-z0-9+.-])(?i:[a-z][a-z0-9+.-]{0,31})://"
          "[^\\s/?#@:]{0,256}:)(?![0-9]{0,5}[/?#])([^\\s@\"'<>]{1,256})(?=@)",
          "password", REDACT_ANYWHERE, FALSE },
        /* A token where the user goes, with no password after it. */
        { "((?<![A-Za-z0-9+.-])(?i:[a-z][a-z0-9+.-]{0,31})://)"
          "((?=[A-Za-z_-]{0,64}[0-9])[A-Za-z0-9_-]{20,256})(?=@)",
          "token", REDACT_ANYWHERE, FALSE },
        /* Addresses that are the credential: whoever has one can post. */
        { "(https://hooks\\.slack(?:-gov)?\\.com/"
          "(?:services|workflows|triggers)/)([A-Za-z0-9_/-]{16,256})",
          "webhook address", REDACT_ANYWHERE, FALSE },
        { "(https://(?:[a-z]{2,8}\\.)?discord(?:app)?\\.com/api/"
          "(?:v[0-9]{1,2}/)?webhooks/[0-9]{8,24}/)([A-Za-z0-9_-]{20,128})",
          "webhook address", REDACT_ANYWHERE, FALSE },
        { "(\\.webhook\\.office\\.com/webhookb2/)([A-Za-z0-9@/_-]{16,512})",
          "webhook address", REDACT_ANYWHERE, FALSE },
        { "(/bot)([0-9]{8,12}:[A-Za-z0-9_-]{35})", "bot token",
          REDACT_ANYWHERE, FALSE },
        /* PuTTY's own format, whose private half has no markers. */
        { "(Private-Lines: [0-9]{1,4}(?:\\r?\\n|\\\\n))"
          "((?:[A-Za-z0-9+/=]{1,128}(?:\\r?\\n(?=[A-Za-z0-9+/=]{16})|"
          "\\\\n(?=[A-Za-z0-9+/=]{16}))?){1,256})",
          "private key", REDACT_ANYWHERE, FALSE },
        /* What signs a link to a private object. */
        { "((?i:X-Amz-(?:Signature|Security-Token)|X-Goog-Signature)=)"
          "([A-Za-z0-9%+/=_-]{16,8192})",
          "signature", REDACT_ANYWHERE, FALSE },
        { "([?&]sig=)([A-Za-z0-9%+/=_-]{16,512})",
          "signature", REDACT_ANYWHERE, FALSE },
        /*
         * curl's -u / --user user:password (VENTURE #178): the user
         * stays, the password goes.  Without a colon there is no
         * password on the line (curl asks for it), so nothing matches.
         */
        { "((?:^|\\s)(?:-u\\s{0,64}|--user(?:\\s{1,64}|=))[\"']?"
          "[^\\s:\"'/]{1,256}:)([^\\s\"']+)",
          "password", REDACT_NOT_CONTAINER, FALSE },
        /*
         * A password glued to a MySQL or MariaDB client's -p, which is
         * the only way to give it there on the command line.  Only after
         * the client's name, because -p means "parents", "port" or
         * "preserve" to everything else.
         */
        { "(\\s-p)([^\\s\"']+)", "password", REDACT_MYSQL, FALSE },
        { "(\\s-p\\s{1,16}[\"']?)([^\\s\"']+)", "password", REDACT_SSHPASS,
          FALSE },
        /*
         * `--password X`.  In a sentence the word after the flag's name is
         * a word, so only where a command is being approved.
         */
        { "((?:^|\\s)--(?i:[a-z0-9-]{0,32}(?:password|passwd|passphrase|"
          "token|secret|api-?key))[ \\t]{1,16}[\"']?)([^\\s\"'-][^\\s\"']{3,})",
          "password or token", REDACT_ANYWHERE, TRUE }
    };
    static gsize built = 0;

    if (g_once_init_enter(&built)) {
        GArray *shapes = g_array_new(FALSE, FALSE, sizeof(RedactShape));
        gsize i;

        for (i = 0; i < G_N_ELEMENTS(assignment_keys); i++) {
            /*
             * The scheme stays with the name.  `X-Auth-Token: Bearer <key>`
             * is an assignment whose value is two words, and taking only
             * the first replaced "Bearer", left the key beside it, and
             * left the bearer pattern below nothing to find it by.
             *
             * And a call is not a value: `int auth = oauth_new(ctx);` was
             * kept as `int auth = [REDACTED]);`.  Only as source code
             * spaces it, with a name for its first argument, so
             * `PASSWORD=hunter(2)` is still a password.
             */
            g_autofree gchar *pattern = g_strdup_printf(
                "((?i:%s)[\"']?\\s{0,64}[:=]\\s{0,64}[\"']?"
                "(?:(?i:" REDACT_SCHEMES ")[ \\t]{1,64}[\"']?)?)"
                "(?!(?<= = )[A-Za-z_][A-Za-z0-9_.:>-]{0,128}"
                "\\((?:[A-Za-z_&*][^\\n\"'`$()]{0,200})?\\)(?:[;,)\\s]|$))"
                "([^\\s\"',;)}]{4,})",
                assignment_keys[i].key);

            add_shape(shapes, pattern, TRUE, assignment_keys[i].kind,
                      REDACT_ANYWHERE, FALSE);
        }

        for (i = 0; i < G_N_ELEMENTS(prefixed); i++)
            add_shape(shapes, prefixed[i].pattern, TRUE, prefixed[i].kind,
                      prefixed[i].where, prefixed[i].approval_only);

        {
            /*
             * Only where a token can start: not in the middle of a word.
             * Without the look-behind "sk-" plus twenty characters is
             * found inside every task id -- "ta" +
             * "sk-01m7eccee891gjaattmk" -- so each "Task task-... failed"
             * notice reached the agent as "Task ta[REDACTED] failed", and
             * the id it needed for clawtilla_task_retry was the one thing
             * it could not read.
             *
             * One pattern of all of them, which passes over the text once
             * and not once for each.
             */
            g_autofree gchar *any = g_strjoinv("|", (gchar **)standalone);
            g_autofree gchar *anchored =
                g_strconcat("(?<![A-Za-z0-9])(?:", any, ")", NULL);

            add_shape(shapes, anchored, FALSE, "API key or token",
                      REDACT_ANYWHERE, FALSE);
        }

        g_once_init_leave(&built, (gsize)shapes);
    }

    return (const GArray *)built;
}

/* ── Private keys ─────────────────────────────────────────────────── */

/*
 * A key's body is looked for this far after its BEGIN line.  The largest
 * RSA key anybody makes is an eighth of it; a file that mentions BEGIN in
 * one place and END in another is not one key.
 */
#define REDACT_KEY_MAX (64 * 1024)

/* A run of base64 at least this long is a line of a key. */
#define REDACT_KEY_RUN (16)

/*
 * And this long where no END line says that a key is what it was: every
 * line of one but the last is 64 or 70, and a name after a mention of the
 * BEGIN line is not.
 */
#define REDACT_KEY_LINE (40)

/*
 * Whether @p starts with @word, and where "-----" comes next.  Not
 * g_str_has_prefix(), which is a macro that asks the length of the whole
 * rest of the text first: a text of nothing but markers took four times as
 * long for twice the length.
 */
static gboolean
starts_with(const gchar *p, const gchar *word)
{
    return strncmp(p, word, strlen(word)) == 0;
}

static const gchar *
next_dashes(const gchar *p)
{
    while ((p = strchr(p, '-')) != NULL && !starts_with(p, "-----"))
        p++;

    return p;
}

static gboolean
is_base64_char(gchar c)
{
    return g_ascii_isalnum(c) || c == '+' || c == '/' || c == '=';
}

/*
 * After the dashes that close the marker @word ("-----BEGIN ") at @at, when
 * it is a private key's; %NULL when it is a certificate's, or prose.
 */
static const gchar *
key_marker_end(const gchar *at, const gchar *word)
{
    const gchar *label = at + strlen(word);
    const gchar *close;

    if (!starts_with(at, word))
        return NULL;

    close = label;
    while (close - label < 64 &&
           (g_ascii_isupper(*close) || g_ascii_isdigit(*close) ||
            *close == ' '))
        close++;

    if (!starts_with(close, "-----") ||
        g_strstr_len(label, close - label, "PRIVATE KEY") == NULL)
        return NULL;

    return close + strlen("-----");
}

/*
 * Past what separates two lines of a key: white space, quotes, and the
 * escapes a line break is written as inside a JSON string or an env file.
 */
static const gchar *
skip_key_separators(const gchar *p)
{
    for (;;) {
        const gchar *q = p;

        while (*q == '\\')
            q++;
        if (q > p && (*q == 'n' || *q == 'r' || *q == 't')) {
            p = q + 1;
        } else if (g_ascii_isspace(*p) || *p == '"' || *p == '\'' ||
                   *p == ',') {
            p++;
        } else {
            return p;
        }
    }
}

/* Whether a line, however its end is written, ends at @p. */
static gboolean
at_line_end(const gchar *p)
{
    return *p == '\0' || *p == '\n' || *p == '\r' || *p == '"' ||
           *p == '\'' || (*p == '\\' && strchr("\\nr", p[1]) != NULL);
}

/*
 * The end of the key body that starts at @body and goes no further than
 * @limit: @body itself when nothing there is one.  @closed: an END line is
 * at @limit.
 */
static const gchar *
key_body_end(const gchar *body, const gchar *limit, gboolean closed)
{
    static const gchar *const headers[] = {
        "Proc-Type:", "DEK-Info:", "Version:", "Comment:"
    };
    const gchar *end = body;
    const gchar *p = body;

    while (p < limit) {
        const gchar *run;
        gboolean header = FALSE;
        gsize i;

        p = skip_key_separators(p);

        for (i = 0; end == body && i < G_N_ELEMENTS(headers); i++) {
            if (!starts_with(p, headers[i]))
                continue;
            while (p < limit && !at_line_end(p))
                p++;
            header = TRUE;
            break;
        }
        if (header)
            continue;

        run = p;
        while (is_base64_char(*p))
            p++;

        if (!closed && !at_line_end(p))
            break;

        /*
         * Every line of a key is long but the last, which is taken only
         * when it follows one and is a line of its own: the words after a
         * key are not part of it.
         */
        if (p - run < (closed ? REDACT_KEY_RUN : REDACT_KEY_LINE) &&
            (p == run || end == body || !at_line_end(p)))
            break;

        end = p;
    }

    return end;
}

/*
 * The start of the key body that ends at @marker, an END line whose BEGIN
 * is not in the text: @marker itself when nothing before it is one.
 */
static const gchar *
key_body_start(const gchar *from, const gchar *marker)
{
    const gchar *start = marker;
    const gchar *p = marker;
    gboolean any = FALSE;

    while (p > from && marker - p < REDACT_KEY_MAX) {
        const gchar *run;

        while (p > from && (g_ascii_isspace(p[-1]) || p[-1] == '"' ||
                            p[-1] == '\'' || p[-1] == ','))
            p--;
        if (p - from >= 2 && p[-2] == '\\' && strchr("nrt", p[-1]) != NULL) {
            p -= 2;
            while (p > from && p[-1] == '\\')
                p--;
            continue;
        }

        run = p;
        while (run > from && is_base64_char(run[-1]))
            run--;
        /* the `n` of an escaped line break belongs to the escape */
        if (run > from && run[-1] == '\\' && run < p &&
            strchr("nrt", *run) != NULL)
            run++;

        if (p - run < REDACT_KEY_RUN && (p == run || start != marker))
            break;

        any = any || p - run >= REDACT_KEY_LINE;
        start = run;
        p = run;
    }

    return any ? start : marker;
}

/* ── What an approval may hide ────────────────────────────────────── */

/* What is being shown to somebody who approves it. */
typedef struct {
    gboolean   prose;   /* for a person, or a file's: not a command line */
    gboolean   passes_on;   /* passes_text_on() said so of it */
    GPtrArray *kinds;   /* what was masked, each once; may be %NULL */
} ApprovalText;

/*
 * Where a command line has been read to, by read_command().  It follows
 * less than a shell does, and says when it has lost the thread.
 */
typedef struct {
    gsize        i;         /* read up to here */
    gboolean     lost;      /* a substitution, a here document: not followed */
    gboolean     comment;
    gchar        quote;     /* open here, or NUL */
    const gchar *word;      /* where the word this is in starts, or %NULL */
    const gchar *first;     /* the first word of the command, or %NULL */
    gboolean     odd;       /* the word is not letters as they stand */
    gboolean     assigns;   /* it has an `=` in it */
    gboolean     program;   /* the command's program has been named */
    const gchar *named;     /* and is this, as it stands, or %NULL */
    gsize        named_length;
    gboolean     unsure;    /* what comes next may be a program, even so */
} CommandRead;

/* One pattern's pass over a text. */
typedef struct {
    const ApprovalText *approval;   /* %NULL to take out all of a match */
    const RedactShape  *shape;
    gsize               followed;   /* follow_command() has read this far */
    RedactWhere         program;    /* and this is what it is in */
    CommandRead         read;
} RedactPass;

static void
note_kind(const ApprovalText *approval, const gchar *kind)
{
    if (approval->kinds == NULL)
        return;

    if (!g_ptr_array_find_with_equal_func(approval->kinds, kind, g_str_equal,
                                          NULL))
        g_ptr_array_add(approval->kinds, (gpointer)kind);
    if (approval->passes_on &&
        !g_ptr_array_find_with_equal_func(approval->kinds,
                                          CLAWT_REDACT_COULD_RUN, g_str_equal,
                                          NULL))
        g_ptr_array_add(approval->kinds, (gpointer)CLAWT_REDACT_COULD_RUN);
}

/*
 * Whether the character at @p of a value means nothing to a shell: it can
 * neither end the word nor start something else that runs.  What is not
 * ASCII is a letter to one.
 */
static gboolean
is_inert(const gchar *p)
{
    if (*p == '$')
        return p[1] != '\0' && strchr("({'\"[", p[1]) == NULL;

    return (guchar)*p >= 0x80 || g_ascii_isalnum(*p) ||
           (*p != '\0' && strchr("_-+=/.,:@%^!*?#~", *p) != NULL);
}

/* How much from @value, of @length at most, is_inert(). */
static gsize
inert_length(const gchar *value, gsize length)
{
    gsize n = 0;

    while (n < length && is_inert(value + n))
        n++;
    return n;
}

/* What shell_quote_at() says of a text it does not follow. */
#define QUOTE_UNKNOWN ('?')

/*
 * The quote the byte at @at of a command is inside, NUL when it is in
 * none, and QUOTE_UNKNOWN after anything this does not follow: a
 * substitution, a here document, a comment.
 */
static gchar
shell_quote_at(const gchar *text, gsize at)
{
    gchar open = '\0';
    gsize i;

    for (i = 0; i < at; i++) {
        const gchar *p = text + i;

        if (open == '\'') {
            if (*p == '\'')
                open = '\0';
            continue;
        }
        if (*p == '`' || starts_with(p, "$("))
            return QUOTE_UNKNOWN;
        if (*p == '\\') {
            if (++i >= at)
                return QUOTE_UNKNOWN;
        } else if (open == '"') {
            if (*p == '"')
                open = '\0';
        } else if (*p == '#' || starts_with(p, "<<") || starts_with(p, "((") ||
                   starts_with(p, "$'")) {
            return QUOTE_UNKNOWN;
        } else if (*p == '"' || *p == '\'') {
            open = *p;
        }
    }

    return open;
}

/*
 * Whether the bytes from @at to @end are the body of a here document, and
 * no line of them ends it.
 */
static gboolean
in_here_document(const gchar *text, gsize at, gsize end)
{
    g_autofree gchar *until = NULL;
    const gchar *open = strstr(text, "<<");
    const gchar *word;
    const gchar *p;
    gsize length;
    gchar quote = '\0';

    if (open == NULL || open >= text + at || open[2] == '<' ||
        shell_quote_at(text, (gsize)(open - text)) != '\0')
        return FALSE;

    p = open + 2;
    if (*p == '-')
        p++;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p == '\'' || *p == '"')
        quote = *p++;
    word = p;
    while (g_ascii_isalnum(*p) || *p == '_')
        p++;
    length = (gsize)(p - word);
    if (length == 0 || (quote != '\0' ? *p != quote
                                      : *p != '\0' && !g_ascii_isspace(*p) &&
                                        strchr(";&|<>", *p) == NULL))
        return FALSE;
    until = g_strndup(word, length);

    /* Its first line is the one after this one, which ends unquoted. */
    p = strchr(p, '\n');
    if (p == NULL || p >= text + at || p[-1] == '\\' ||
        memchr(word, '"', (gsize)(p - word)) != NULL ||
        g_strstr_len(word, p - word, "<<") != NULL ||
        (quote == '\0' && memchr(word, '\'', (gsize)(p - word)) != NULL))
        return FALSE;

    while (p != NULL && p < text + end) {
        const gchar *line = p + 1;

        while (*line == '\t')
            line++;
        if (starts_with(line, until) &&
            (line[length] == '\n' || line[length] == '\0'))
            return FALSE;
        p = strchr(p + 1, '\n');
    }

    return TRUE;
}

/* Whether @word, of @length bytes, is one of @list. */
static gboolean
word_is_one_of(const gchar *word, gsize length, const gchar *const *list)
{
    guint i;

    for (i = 0; list[i] != NULL; i++)
        if (strlen(list[i]) == length && strncmp(word, list[i], length) == 0)
            return TRUE;
    return FALSE;
}

/*
 * Whether something in @text may take a quoted text, or a here document,
 * for a program: a shell, and what hands a command to one.
 */
static const gchar *const interpreters[] = {
    "eval", "source", "alias", "trap", "xargs", "parallel", "watch", "su",
    "script", "at", "batch", "crontab", "python", "python3", "perl",
    "ruby", "node", "sh", "bash", "zsh", "dash", "ksh", "mksh", "csh",
    "tcsh", "fish", "ash", "busybox", "ssh", NULL
};

static gboolean
names_a_shell(const gchar *text)
{
    const gchar *p = text;

    while (*p != '\0') {
        const gchar *word;
        gsize length;

        while (*p != '\0' && !g_ascii_isalnum(*p) && *p != '_' && *p != '.')
            p++;
        word = p;
        while (g_ascii_isalnum(*p) || *p == '_' || *p == '-' || *p == '.')
            p++;
        length = (gsize)(p - word);

        /* `x.sh`, `${b}sh`; `. file`; any `-c`; `$X` where a word goes */
        if ((length >= 3 && starts_with(p - 3, ".sh")) ||
            (length == 1 && *word == '.') ||
            (length >= 1 && word > text && word[-1] == '-' &&
             memchr(word, 'c', length) != NULL && length <= 4) ||
            (word > text && word[-1] == '$') ||
            word_is_one_of(word, length, interpreters))
            return TRUE;
        if (length == 0 && *p != '\0')
            p++;
    }

    return FALSE;
}

/* After a `|` at @p: whether what reads it only shows, counts or sorts. */
static gboolean
pipe_is_quiet(const gchar *p)
{
    static const gchar *const quiet[] = {
        "jq", "yq", "grep", "egrep", "fgrep", "rg", "head", "tail", "wc",
        "sort", "uniq", "cut", "tr", "cat", "column", "nl", "base64",
        "sha256sum", "md5sum", NULL
    };
    const gchar *word;

    if (*p == '&')
        p++;
    while (g_ascii_isspace(*p))
        p++;
    word = p;
    while (g_ascii_isalnum(*p))
        p++;

    return (*p == '\0' || g_ascii_isspace(*p) || *p == '|' || *p == ';') &&
           word_is_one_of(word, (gsize)(p - word), quiet);
}

/*
 * Whether the command @text may hand a text that is in it to something that
 * runs it: `echo password=x | sed s/password=// | sh` runs x.  A masked
 * value there is said to be one that could run (#1031).  What is certain
 * not to is what is listed: any other program at the end of a pipe counts,
 * and so does a file that is written while more of the command follows.
 */
static gboolean
passes_text_on(const gchar *text)
{
    static const gchar *const readers[] = {
        "awk", "gawk", "mawk", "nawk", "sed", "gsed", "php", "lua", "luajit",
        "tclsh", "wish", "expect", "Rscript", "R", "julia", "ghc", "runghc",
        "guile", "emacs", "ed", "ex", "vi", "vim", "nvim", "m4", "dc", "make",
        "gmake", "gdb", "sqlite", "psql", "bun", "deno", "pwsh", "pypy",
        "tee", "dd", "exec", "env", "find", NULL
    };
    const gchar *p;

    if (names_a_shell(text) || strstr(text, "$(") != NULL ||
        strstr(text, "${") != NULL || strstr(text, "<(") != NULL ||
        strstr(text, ">(") != NULL || strchr(text, '`') != NULL)
        return TRUE;

    for (p = text; *p != '\0'; p++) {
        if (g_ascii_isalnum(*p) && (p == text || !g_ascii_isalnum(p[-1]))) {
            const gchar *word = p;
            gsize length;

            while (g_ascii_isalnum(p[1]) || p[1] == '.')
                p++;
            /* `python3.11` is python */
            length = (gsize)(p + 1 - word);
            while (length > 1 && (g_ascii_isdigit(word[length - 1]) ||
                                  word[length - 1] == '.'))
                length--;
            if (word_is_one_of(word, length, readers) ||
                (length < (gsize)(p + 1 - word) &&
                 (word_is_one_of(word, length, interpreters))))
                return TRUE;
            /* `s"h"`, `s\h`: a name spelled so that it is not read as one */
            if ((p[1] == '"' || p[1] == '\'' || p[1] == '\\') &&
                g_ascii_isalnum(p[1 + strspn(p + 1, "\"'\\")]))
                return TRUE;
        } else if (*p == '|') {
            if (p[1] == '|')
                p++;
            else if (!pipe_is_quiet(p + 1))
                return TRUE;
        } else if (*p == '>') {
            const gchar *file = p + 1 + strspn(p + 1, "> \t");

            if (*file != '&' && !starts_with(file, "/dev/null") &&
                strpbrk(file, ";&|\n") != NULL)
                return TRUE;
        }
    }

    return FALSE;
}

/*
 * Whether the block from its BEGIN line at @start to the end of its END
 * line at @end is a key and nothing else where it stands in a command.
 *
 * What is between two markers is run by whatever runs the command, unless
 * it is a text there, and a line of base64 may be the name of a program.
 * So it is hidden only as one quoted word, or in a here document, with no
 * header line -- a comment there can say anything -- and no shell for it
 * to go to (#1031).  Anything else is shown.
 */
static gboolean
is_a_key_in_a_command(const gchar *text, const gchar *start,
                      const gchar *body, const gchar *next, const gchar *end)
{
    const gchar *p = skip_key_separators(body);
    const gchar *first = p;
    gchar quote;

    while (is_base64_char(*p))
        p++;
    if (p - first < REDACT_KEY_LINE)
        return FALSE;

    for (p = body; p < next; p++) {
        if (*p == '\\' && (p[1] == 'n' || p[1] == 'r'))
            p++;
        else if (!is_base64_char(*p) && !g_ascii_isspace(*p))
            return FALSE;
    }

    if (names_a_shell(text))
        return FALSE;

    quote = shell_quote_at(text, (gsize)(start - text));

    return quote == '\'' || quote == '"' ||
           in_here_document(text, (gsize)(start - text), (gsize)(end - text));
}

/* And in a file or a message: key lines, and a real key's own headers. */
static gboolean
is_a_key_in_prose(const gchar *body, const gchar *next)
{
    const gchar *p = skip_key_separators(body);

    while (p < next) {
        const gchar *line = p;

        if (starts_with(p, "Proc-Type: 4,ENCRYPTED")) {
            p += strlen("Proc-Type: 4,ENCRYPTED");
        } else if (starts_with(p, "DEK-Info: ")) {
            p += strlen("DEK-Info: ");
            while (g_ascii_isupper(*p) || g_ascii_isdigit(*p) || *p == '-' ||
                   *p == ',')
                p++;
        } else {
            while (is_base64_char(*p))
                p++;
        }
        if (p == line || !at_line_end(p))
            return FALSE;
        p = skip_key_separators(p);
    }

    return TRUE;
}

/*
 * After the header lines a PGP key has between its BEGIN line and its body
 * at @body: they are left in, since a comment can say anything.
 */
static const gchar *
after_armor_headers(const gchar *body, const gchar *next)
{
    static const gchar *const headers[] = {
        "Version: ", "Comment: ", "Charset: ", "Hash: ", "MessageID: "
    };
    const gchar *p = skip_key_separators(body);
    const gchar *start = body;
    gsize i = 0;

    while (i < G_N_ELEMENTS(headers)) {
        if (!starts_with(p, headers[i])) {
            i++;
            continue;
        }
        while (p < next && !at_line_end(p))
            p++;
        p = start = skip_key_separators(p);
        i = 0;
    }

    return start;
}

/*
 * @text with its private keys taken out whole, or %NULL when it has none.
 *
 * Only the BEGIN line was taken for as long as this was a pattern among
 * the others: the one line of a key that is no secret, with the key left
 * under it (#1034).  A scan rather than a pattern, because a body is as
 * long as the text and every pattern here is bounded.  No body reaches
 * past the next five dashes, so a text of nothing but BEGIN lines is read
 * once and not once for each.
 */
static gchar *
redact_private_keys(const gchar *text, const ApprovalText *approval)
{
    GString *out;
    const gchar *copied = text;
    const gchar *p = text;

    if (strstr(text, "PRIVATE KEY") == NULL)
        return NULL;

    out = g_string_sized_new(strlen(text));

    while ((p = next_dashes(p)) != NULL) {
        const gchar *body = key_marker_end(p, "-----BEGIN ");
        const gchar *start = p;
        const gchar *end;
        const gchar *next;
        const gchar *closed = NULL;

        if (body != NULL) {
            const gchar *limit;

            next = next_dashes(body);
            limit = next != NULL ? next : body + strlen(body);
            if (next != NULL && next - body < REDACT_KEY_MAX)
                closed = key_marker_end(next, "-----END ");
            else if (limit - body > REDACT_KEY_MAX)
                limit = body + REDACT_KEY_MAX;

            end = key_body_end(body, limit, closed != NULL);
            if (end > body && closed != NULL)
                end = closed;

            if (approval != NULL && approval->prose && closed != NULL) {
                const gchar *armor = after_armor_headers(body, next);

                if (armor > body)
                    start = body = armor;
            }

            if (approval != NULL &&
                (end == body ||
                 (closed != NULL && !approval->prose &&
                  !is_a_key_in_a_command(text, start, body, next, end)) ||
                 (closed != NULL && approval->prose &&
                  !is_a_key_in_prose(body, next)) ||
                 (closed == NULL && !approval->prose))) {
                p = body;
                continue;
            }
        } else if ((end = key_marker_end(p, "-----END ")) != NULL) {
            start = approval != NULL ? p : key_body_start(copied, p);
            if (start == p) {
                p = end;
                continue;
            }
        } else {
            p++;
            continue;
        }

        g_string_append_len(out, copied, start - copied);
        g_string_append(out, "[REDACTED]");
        if (approval != NULL)
            note_kind(approval, "private key");
        copied = p = end;
    }

    g_string_append(out, copied);

    return g_string_free(out, FALSE);
}

/*
 * Whether the quote just before @name opens a text that @name starts, read
 * the way a shell reads it.  `Y="a "bearer x` closes one there, and `x` is
 * a command; `-H "Bearer x"` opens one, and it is a header.  Also a member
 * of a JSON object given whole in single quotes.  Anything this does not
 * follow -- a substitution, a here document -- is a no.
 */
static gboolean
opens_a_text(const gchar *text, const gchar *name)
{
    const gchar *open = NULL;       /* the quote we are inside */
    const gchar *p;
    guint inner = 0;                /* single quotes since a double one */

    for (p = text; p < name - 1; p++) {
        if (open == NULL) {
            if (*p == '\\' && p + 1 < name - 1)
                p++;
            else if (*p == '\\')
                return FALSE;
            else if (*p == '`' || starts_with(p, "$(") ||
                     starts_with(p, "<<") || starts_with(p, "$'") ||
                     *p == '#')
                return FALSE;
            else if (*p == '"' || *p == '\'') {
                open = p;
                inner = 0;
            }
        } else if (*open == '\'') {
            if (*p == '\'')
                open = NULL;
        } else {
            if (*p == '\\' || *p == '`' || starts_with(p, "$("))
                return FALSE;
            if (*p == '\'')
                inner++;
            else if (*p == '"')
                open = NULL;
        }
    }

    if (open == NULL)
        return *p == '"' || *p == '\'';

    if (*open == '"')
        return *p == '\'' && inner % 2 == 0;

    /* `'{"a": "b", "password": "x"}'` */
    if (*p != '"' || (open[1] != '{' && open[1] != '['))
        return FALSE;
    for (p = open; p < name; p++)
        if (strchr(";&|\n", *p) != NULL)
            return FALSE;
    return TRUE;
}

/* Whether @text goes on to run what @name, an assignment at @at, holds. */
static gboolean
name_is_used(const gchar *text, const gchar *name)
{
    g_autofree gchar *id = NULL;
    g_autofree gchar *plain = NULL;
    g_autofree gchar *braced = NULL;
    const gchar *p;

    for (p = name; g_ascii_isalnum(*p) || *p == '_'; p++)
        ;
    id = g_strndup(name, (gsize)(p - name));
    plain = g_strconcat("$", id, NULL);
    braced = g_strconcat("${", id, NULL);

    return strstr(text, plain) != NULL || strstr(text, braced) != NULL ||
           strstr(text, "${!") != NULL ||
           g_strstr_len(text, name - text, "alias") != NULL;
}

/*
 * How much of a value may be hidden from somebody approving the text it is
 * in: the bytes from @value, and none when what looks like a secret could
 * be what runs (#1031).
 *
 * The value of `NAME=` in a command is whatever its author put there, so
 * nothing that can execute may go: not shell syntax, nor what follows it,
 * nor a word that is not the value at all -- after `TOKEN= `, `X=bearer `
 * or a line break the next word is the command.  When it is not certain,
 * it is shown.
 */
static gsize
approval_hides(const gchar *text, gsize match_start, gsize value_start,
               gsize value_end, const ApprovalText *kind)
{
    const gchar *value = text + value_start;
    const gchar *name = text + match_start;
    const gchar *sep = value;
    const gchar *word;
    const gchar *p;
    gsize length = inert_length(value, value_end - value_start);
    gboolean gap = FALSE;

    if (length == 0)
        return 0;

    /* A program or a place is what the reader is asked about. */
    if (*value == '/' || starts_with(value, "./") ||
        starts_with(value, "../") ||
        g_strstr_len(value, (gssize)length, "://") != NULL)
        return 0;

    /* `Bearer $API_TOKEN` holds no secret, and says which one is meant. */
    if (*value == '$') {
        for (p = value + 1; g_ascii_isalnum(*p) || *p == '_'; p++)
            ;
        if ((gsize)(p - value) >= length)
            return 0;
    }

    /* The whole name: the pattern may have begun inside it. */
    while (name < value && g_ascii_isspace(*name))
        name++;
    while (name > text && (g_ascii_isalnum(name[-1]) || name[-1] == '_' ||
                           name[-1] == '-'))
        name--;
    word = name;
    while (word > text && !g_ascii_isspace(word[-1]))
        word--;

    for (p = name; p < value; p++) {
        if (*p == '\n' || *p == '\r')
            return 0;
        gap = gap || g_ascii_isspace(*p);
    }

    while (sep > name && (g_ascii_isspace(sep[-1]) || sep[-1] == '"' ||
                          sep[-1] == '\''))
        sep--;

    if (!gap) {
        /* `TOKEN=x; $TOKEN` runs x, and so does an alias. */
        if (sep > name && sep[-1] == '=' && name_is_used(text, name))
            return 0;

        /* `registry/token:latest`: a tag, not a password. */
        if (!kind->prose && sep == value && sep > name && sep[-1] == ':' &&
            strcspn(value, "0123456789") >= length)
            return 0;

        return length;
    }

    /*
     * `TOKEN= x` and `A=bearer x` run x, whoever the text is for: an
     * assignment ends at the first white space outside a quote.
     */
    if (memchr(word, '=', (gsize)(name - word)) != NULL &&
        !(name > text && (name[-1] == '"' || name[-1] == '\'') &&
          opens_a_text(text, name)))
        return 0;
    for (p = name; p < value; p++) {
        if (*p != '=' || p == name || g_ascii_isspace(p[-1]))
            continue;
        if (p[1] != '"' && p[1] != '\'')
            return 0;
        return shell_quote_at(text, (gsize)(p + 1 - text)) == '\0' ? length
                                                                   : 0;
    }

    if (kind->prose)
        return length;

    /*
     * In a command, only where the name starts a text of its own.  After
     * any other word it may be that word's argument, and the next word
     * the program: `sudo -u bearer x`.
     */
    for (p = name; p > text && (p[-1] == ' ' || p[-1] == '\t' ||
                                p[-1] == '-'); p--)
        ;
    if (p == text || (p[-1] == '\n' && (p - text < 2 || p[-2] != '\\')))
        return length;

    return name > text && opens_a_text(text, name) ? length : 0;
}

/*
 * Whether the word after the flag at @flag is the flag's, in a command
 * where `--password` is one: not when something before it has taken the
 * flag for its own argument, as `sudo -p --password x` and
 * `cat < --password x` do, and x runs.
 */
static gboolean
flag_has_a_value(const gchar *text, const gchar *flag)
{
    const gchar *p = flag;
    const gchar *end;

    while (p > text && (g_ascii_isspace(p[-1]) || p[-1] == '\\'))
        p--;
    end = p;
    while (p > text && !g_ascii_isspace(p[-1]))
        p--;

    return end > p && strchr("<>&|;(`\"'", end[-1]) == NULL &&
           (*p != '-' || memchr(p, '=', (gsize)(end - p)) != NULL);
}

/* The word that ends at @end: the command's program, or something else. */
static void
end_command_word(CommandRead *read, const gchar *end)
{
    /* The next word is a program, or a new command, after these. */
    static const gchar *const opens[] = {
        "if", "then", "elif", "else", "while", "until", "do", "time",
        "coproc", NULL
    };
    static const gchar *const grammar[] = {
        "for", "select", "case", "function", "in", "esac", "done", "fi", NULL
    };
    gsize length;

    if (read->word == NULL)
        return;

    length = (gsize)(end - read->word);
    if (read->first == NULL)
        read->first = read->word;
    if (!read->program) {
        if (word_is_one_of(read->word, length, grammar))
            read->unsure = TRUE;
        else if (!read->assigns && !word_is_one_of(read->word, length, opens)) {
            read->program = TRUE;
            read->named = read->odd ? NULL : read->word;
            read->named_length = length;
        }
        if (read->odd)
            read->unsure = TRUE;
    }
    read->word = NULL;
    read->odd = FALSE;
    read->assigns = FALSE;
}

/*
 * Reads the command line @text on to @at.  Everything that starts a new
 * command is one here; everything that could make the next word a program
 * without being understood leaves `unsure` set until then; and what cannot
 * be read on past at all is `lost`.  Each byte is read once in a pass.
 */
static void
read_command(CommandRead *read, const gchar *text, gsize at)
{
    while (read->i < at && !read->lost) {
        const gchar *p = text + read->i++;

        if (read->comment) {
            read->comment = *p != '\n';
            if (read->comment)
                continue;
        }
        if (read->quote == '\'') {
            if (*p == '\'')
                read->quote = '\0';
            continue;
        }
        if (*p == '`' || starts_with(p, "$(")) {
            read->lost = TRUE;
        } else if (read->quote == '"') {
            if (*p == '"')
                read->quote = '\0';
            else if (*p == '\\')
                read->i++;
            else if (starts_with(p, "${"))
                read->lost = TRUE;
        } else if (*p == ' ' || *p == '\t') {
            end_command_word(read, p);
        } else if ((*p == '&' && (p[1] == '>' ||
                                  (p > text && (p[-1] == '>' ||
                                                p[-1] == '<')))) ||
                   (*p == '|' && p > text && p[-1] == '>')) {
            end_command_word(read, p);
            read->unsure = TRUE;
        } else if (*p == '\n' || *p == ';' || *p == '&' || *p == '|') {
            read->word = read->first = read->named = NULL;
            read->odd = read->assigns = FALSE;
            read->program = read->unsure = FALSE;
        } else if (*p == '#' && read->word == NULL) {
            read->comment = TRUE;
        } else if (starts_with(p, "<<") || starts_with(p, "$'") ||
                   starts_with(p, "$\"")) {
            read->lost = TRUE;
        } else if (strchr("<>(){}[]!", *p) != NULL) {
            end_command_word(read, p);
            read->unsure = TRUE;
        } else {
            if (*p == '\\') {
                read->i++;
                /* The next line is this one's, and may be the same word. */
                if (p[1] == '\n' && read->word == NULL)
                    continue;
                if (p[1] == '\n')
                    read->unsure = TRUE;
            }
            if (read->word == NULL)
                read->word = p;
            if (*p == '\'' || *p == '"')
                read->quote = *p;
            read->assigns = read->assigns || *p == '=';
            read->odd = read->odd || strchr("\\'\"$*?~", *p) != NULL;
        }
    }

    if (read->i > at)
        read->lost = TRUE;
}

/*
 * Whether the flag at @at of a command is a word of its own, and the
 * command's own program is one of @list.  Any word used to do: in
 * `A=sshpass command -p x` and `echo mysql; x -px` nothing of the kind is
 * run, and x is hidden from whoever is asked about it.
 */
static gboolean
flag_is_of(RedactPass *pass, const gchar *text, gsize at,
           const gchar *const *list)
{
    const CommandRead *read = &pass->read;
    const gchar *name;
    gsize length;
    gsize i;

    read_command(&pass->read, text, at);
    if (read->lost || read->comment || read->unsure || read->quote != '\0' ||
        read->word != NULL || !read->program || read->named == NULL)
        return FALSE;

    name = read->named;
    length = read->named_length;
    for (i = 0; i < read->named_length; i++)
        if (read->named[i] == '/') {
            name = read->named + i + 1;
            length = read->named_length - i - 1;
        }

    return word_is_one_of(name, length, list);
}

/* Whether @value names a file: `@x`, `:=@x`, `==@x`, `file:x`, `~/x`. */
static gboolean
is_a_file(const gchar *value)
{
    const gchar *at = value + strspn(value, "=:");

    return *at == '@' || starts_with(value, "~/") ||
           starts_with(value, "file:") || starts_with(value, "fileb:");
}

/*
 * Whether the value at @value, of the assignment at @at, is a file whose
 * contents are read, and so what is sent: `curl -F password=@id_rsa`,
 * httpie's `password=@x` and `password:=@x`, `--from-file=token=id_rsa`.
 * Which file is what the reader is asked about, and its name no secret
 * (#1034).  curl's --form-string takes an @ as it stands, and so does an
 * assignment before the program; in what is no command only a path is one.
 */
static gboolean
value_is_a_file(RedactPass *pass, const gchar *text, gsize at,
                const gchar *value)
{
    static const gchar *const literal[] = { "--form-string", NULL };
    static const gchar *const files[] = {
        "--from-file", "--from-env-file", NULL
    };
    const gchar *word = text + at;
    const gchar *end;
    const gchar *option;

    if (pass->approval->prose)
        return is_a_file(value) &&
               strchr("/~.", value[strspn(value, "=:@")]) != NULL;

    while (g_ascii_isspace(*word))
        word++;
    while (word > text && !g_ascii_isspace(word[-1]))
        word--;

    /* `--flag=name=value`, or the word before this one */
    end = word + strcspn(word, "= \t\n");
    if (*word != '-' || *end != '=' || end >= value) {
        for (end = word; end > text && g_ascii_isspace(end[-1]); end--)
            ;
        word = end;
        while (word > text && !g_ascii_isspace(word[-1]))
            word--;
    }
    option = word + strspn(word, "\"'");
    if (option < end && word_is_one_of(option, (gsize)(end - option), files))
        return TRUE;
    if (!is_a_file(value) ||
        (option < end &&
         word_is_one_of(option, (gsize)(end - option), literal)))
        return FALSE;

    read_command(&pass->read, text, at);
    return pass->read.lost || pass->read.unsure || pass->read.program ||
           pass->read.quote != '\0';
}

/*
 * Whether every word between a command's program and the flag at @at is
 * dashes and letters of @flags, none of which takes the next word: after
 * `sshpass -f x` comes a command, and `curl -o -u a:b` fetches a:b.
 */
static gboolean
only_flags_before(const RedactPass *pass, const gchar *text, gsize at,
                  const gchar *flags)
{
    const gchar *p = pass->read.named + pass->read.named_length;

    while (p < text + at) {
        while (p < text + at && (*p == ' ' || *p == '\t'))
            p++;
        if (p == text + at)
            break;
        if (*p++ != '-')
            return FALSE;
        while (p < text + at && *p != ' ' && *p != '\t')
            if (strchr(flags, *p++) == NULL)
                return FALSE;
    }

    return TRUE;
}

/*
 * Whether the bytes from @start to @end of a command are no program's name
 * but an argument of a program that has been named.  A rule of what is
 * certain, because each thing left to be uncertain has been a way to have
 * a program run unseen (#1031).
 */
static gboolean
is_an_argument(RedactPass *pass, const gchar *text, gsize start, gsize end)
{
    read_command(&pass->read, text, start);
    if (pass->read.lost || pass->read.comment)
        return in_here_document(text, start, end) && !names_a_shell(text);

    return pass->read.program && !pass->read.unsure;
}

/* Or part of a word whose beginning is shown: `NAME=`, `-p`, `"Bearer `. */
static gboolean
is_in_a_shown_word(RedactPass *pass, const gchar *text, gsize start,
                   gsize end)
{
    const gchar *before = text + start;

    while (before > text && (before[-1] == '"' || before[-1] == '\''))
        before--;
    if (before > text && !g_ascii_isspace(before[-1]) &&
        strchr(";&|()<>`{}!", before[-1]) == NULL)
        return TRUE;

    if (is_an_argument(pass, text, start, end))
        return TRUE;

    return !pass->read.lost && !pass->read.comment &&
           pass->read.quote != '\0' && pass->read.word != NULL &&
           pass->read.word + strspn(pass->read.word, "\"'") < before;
}

/*
 * How much of what is shaped like a key, from @start to @end, may be
 * hidden.  A name can be given that shape by whoever chooses it, and the
 * name of a package, a program, a file or a host is what the reader is
 * asked about: `npm i sk-proj-...` installs one (#1031).
 */
static gsize
approval_hides_key(RedactPass *pass, const gchar *text, gsize start,
                   gsize end)
{
    const ApprovalText *kind = pass->approval;
    static const gchar *const takes_a_name[] = {
        /* installs, fetches or runs what it is given the name of */
        "i", "install", "add", "ci", "exec", "x", "run", "dlx", "create",
        "init", "require", "get", "pull", "clone", "upgrade", "update", "up",
        "npx", "bunx", "pnpx", "uvx", "pipx", "tool", "start", "enable",
        "apply", "import", "load", "use",
        /* runs its argument */
        "sudo", "doas", "env", "exec", "command", "builtin", "nohup", "nice",
        "ionice", "time", "timeout", "setsid", "stdbuf", "chroot", "unshare",
        "flatpak-spawn", "systemd-run", "strace", "coproc", "then", "do",
        "else", "if", "while", "until", "function", "find", "fd", "entr",
        "bwrap", "firejail", "fakeroot", "taskset", "chrt", "runuser",
        "gdb", "perf", "ltrace", "valgrind",
        /* or touches a file of that name */
        "rm", "mv", "cp", "ln", "chmod", "chown", "cd", "make", "just",
        "source", ".", NULL
    };
    const gchar *key = text + start;
    const gchar *word = key;
    const gchar *first;
    const gchar *p;
    gchar before = start > 0 ? key[-1] : '\0';
    const gchar *after = text + end;

    if (before == '/' || before == '.' || before == '@' || before == '\\' ||
        *after == '/' || *after == '\\' ||
        (*after == '.' && g_ascii_isalnum(after[1])))
        return 0;
    if (kind->prose)
        return end - start;

    while (word > text && !g_ascii_isspace(word[-1]) &&
           strchr(";&|(`", word[-1]) == NULL)
        word--;

    /* `NAME=key`, `--flag=key`; a quote after the equals sign too. */
    p = key;
    if (p > word && (p[-1] == '"' || p[-1] == '\''))
        p--;
    if (p > word && p[-1] == '=') {
        const gchar *q = word;

        while (g_ascii_isalnum(*q) || *q == '_' || *q == '-')
            q++;
        if (q == p - 1)
            return name_is_used(text, word) ? 0 : end - start;
    }

    /* What could run it is not certain not to: shown, and not only said. */
    if (kind->passes_on || !is_an_argument(pass, text, start, end))
        return 0;

    /* Not after one that runs, installs or fetches what it is given. */
    first = pass->read.lost ? NULL : pass->read.first;
    for (p = first; p != NULL && p < key;) {
        gchar one[16];
        gsize n = 0;

        /* As the shell has it, without the quotes; and `-exec` is exec. */
        while (p < key && (g_ascii_isspace(*p) || *p == '-'))
            p++;
        for (; p < key && !g_ascii_isspace(*p); p++)
            if (n < sizeof one && strchr("\\'\"", *p) == NULL)
                one[n++] = *p;
        if (word_is_one_of(one, n, takes_a_name))
            return 0;
    }

    return end - start;
}

/*
 * Reads @text on to @upto and says which program's arguments that is in,
 * so far as a flag means something else to it.  Each byte is read once in
 * a pass, however many matches there are.
 */
static RedactWhere
follow_command(RedactPass *pass, const gchar *text, gsize upto)
{
    static const gchar *const containers[] = {
        "docker", "podman", "nerdctl", NULL
    };
    static const gchar *const mysqls[] = {
        "mysql", "mariadb", "mysqldump", "mysqladmin", "mariadb-dump",
        "mariadb-admin", NULL
    };
    static const gchar *const others[] = {
        "curl", "ssh", "scp", "sftp", "rsync", NULL
    };

    while (pass->followed < upto) {
        const gchar *p = text + pass->followed;
        gsize length = 0;

        while (g_ascii_isalnum(p[length]) || p[length] == '-' ||
               p[length] == '_')
            length++;

        if (length == 0) {
            if (*p == ';' || *p == '&' || *p == '|' ||
                (*p == '\n' && (pass->followed == 0 || p[-1] != '\\')))
                pass->program = REDACT_ANYWHERE;
            pass->followed++;
            continue;
        }
        if (word_is_one_of(p, length, containers))
            pass->program = REDACT_NOT_CONTAINER;
        else if (word_is_one_of(p, length, mysqls))
            pass->program = REDACT_MYSQL;
        else if (length == 7 && starts_with(p, "sshpass"))
            pass->program = REDACT_SSHPASS;
        else if (word_is_one_of(p, length, others))
            pass->program = REDACT_ANYWHERE;
        pass->followed += length;
    }

    return pass->program;
}

/*
 * Whether the flag matched at @at of a command, one of the three that mean
 * a password to one program only, is that program's: `-u name:password` is
 * curl's, and `python -u x:y.py` runs a file.
 */
static gboolean
approval_flag_fits(RedactPass *pass, const gchar *text, gsize at)
{
    static const gchar *const curl[] = { "curl", NULL };
    static const gchar *const sshpass[] = { "sshpass", NULL };
    static const gchar *const mysqls[] = {
        "mysql", "mariadb", "mysqldump", "mysqladmin", "mariadb-dump",
        "mariadb-admin", NULL
    };

    while (g_ascii_isspace(text[at]))
        at++;

    switch (pass->shape->where) {
    case REDACT_SSHPASS:
        return flag_is_of(pass, text, at, sshpass) &&
               only_flags_before(pass, text, at, "v");
    case REDACT_MYSQL:
        return flag_is_of(pass, text, at, mysqls);
    case REDACT_NOT_CONTAINER:
        return flag_is_of(pass, text, at, curl) &&
               (only_flags_before(pass, text, at, "sSfLkivgGNOJRI#0") ||
                flag_has_a_value(text, text + at));
    case REDACT_ANYWHERE:
        break;
    }

    return TRUE;
}

/*
 * Whether the value at @value, of @length, is one that is no secret: the
 * name of a variable, or two (`$USER:$PASS`), which says where a secret is
 * and not what; or a word a setting has instead of one (`--token auto`,
 * `AUTH=none`).  A name is in capitals, since a password may well begin
 * with a dollar sign.  What `$(...)` holds runs, and is no name.
 */
static gboolean
is_no_secret(const gchar *value, gsize length)
{
    static const gchar *const words[] = {
        "none", "null", "true", "false", "auto", "default", "basic",
        "enabled", "disabled", "required", "optional", "undefined", "never",
        "always", "prompt", NULL
    };
    const gchar *end = value + length;
    const gchar *p = value;

    if (word_is_one_of(value, length, words))
        return TRUE;

    while (p < end && *p == '$') {
        gboolean braced = p[1] == '{';
        const gchar *name = p + (braced ? 2 : 1);

        if (!g_ascii_isupper(*name) && *name != '_')
            return FALSE;
        for (p = name; p < end && (g_ascii_isupper(*p) ||
                                   g_ascii_isdigit(*p) || *p == '_'); p++)
            ;
        /* the patterns end a value before the brace */
        if (braced && *p != '}')
            return FALSE;
        if (braced && p < end)
            p++;
        if (p == end)
            return TRUE;
        if (*p != ':')
            return FALSE;
        p++;
    }

    return FALSE;
}

/* One match, replaced by as much of a mask as what it is in allows. */
static gboolean
mask_match(const GMatchInfo *info, GString *out, gpointer data)
{
    RedactPass *pass = data;
    const ApprovalText *approval = pass->approval;
    const RedactShape *shape = pass->shape;
    const gchar *text = g_match_info_get_string(info);
    gint start = 0;
    gint end = 0;
    gint value = -1;
    gint value_end = -1;
    gsize hidden = 0;
    gboolean fits = TRUE;

    g_match_info_fetch_pos(info, 0, &start, &end);
    if (shape->keeps_prefix)
        g_match_info_fetch_pos(info, 2, &value, &value_end);
    else
        value = start, value_end = end;

    if (shape->where != REDACT_ANYWHERE) {
        RedactWhere in = follow_command(pass, text, (gsize)start);

        fits = (shape->where == REDACT_NOT_CONTAINER)
            ? in != REDACT_NOT_CONTAINER : in == shape->where;
    }

    if (value < 0 || !fits) {
        g_string_append_len(out, text + start, end - start);
        return FALSE;
    }

    if (shape->keeps_prefix &&
        is_no_secret(text + value, (gsize)(value_end - value))) {
        hidden = 0;
    } else if (approval == NULL) {
        hidden = (gsize)(value_end - value);
    } else if (approval->prose && !shape->approval_only &&
               g_strcmp0(shape->kind, "private key") == 0 &&
               starts_with(text + start, "Private-Lines")) {
        /* Nothing but lines of base64, which is all it matches. */
        hidden = (gsize)(value_end - value);
    } else if (!shape->keeps_prefix) {
        hidden = approval_hides_key(pass, text, (gsize)start,
                                    (gsize)end);
    } else if (shape->where != REDACT_ANYWHERE && !approval->prose) {
        /* the program's own word, whose value nothing else separates */
        if (approval_flag_fits(pass, text, (gsize)start))
            hidden = inert_length(text + value, (gsize)(value_end - value));
    } else if (shape->approval_only) {
        const gchar *flag = text + start;

        while (g_ascii_isspace(*flag))
            flag++;
        if (flag_has_a_value(text, flag) && !is_a_file(text + value) &&
            text[value] != '/' &&
            text[value] != '.' && text[value] != '$')
            hidden = inert_length(text + value, (gsize)(value_end - value));
    } else if (!value_is_a_file(pass, text, (gsize)start, text + value)) {
        hidden = approval_hides(text, (gsize)start, (gsize)value,
                                (gsize)value_end, approval);
    }

    /* Whatever the shape says, a word that could be what runs is shown. */
    if (hidden > 0 && approval != NULL && !approval->prose &&
        shape->keeps_prefix &&
        !is_in_a_shown_word(pass, text, (gsize)value,
                            (gsize)value + hidden))
        hidden = 0;

    g_string_append_len(out, text + start, value - start);
    if (hidden > 0) {
        g_string_append(out, "[REDACTED]");
        if (approval != NULL)
            note_kind(approval, shape->kind);
    }
    g_string_append_len(out, text + value + hidden,
                        end - value - (gint)hidden);
    return FALSE;
}

/* ── Redaction ────────────────────────────────────────────────────── */

/* @approval: %NULL to take out all of every match. */
static gchar *
redact_text(const gchar *text, const ApprovalText *approval)
{
    const GArray *shapes = redact_shapes();
    gchar *work;
    gchar *keys;
    guint i;

    /*
     * Valid UTF-8 first (VENTURE #742).  GRegex refuses a subject that is
     * not, g_regex_replace() returns NULL, and the loop below kept the
     * text as it was -- so one stray byte in a libreclaw log line
     * carried the bearer key beside it, unredacted, to the log ring and
     * every client.  The byte becomes U+FFFD; the line was going to be
     * read by a person, who loses nothing.
     */
    work = g_utf8_make_valid(text, -1);

    keys = redact_private_keys(work, approval);
    if (keys != NULL) {
        g_free(work);
        work = keys;
    }

    for (i = 0; i < shapes->len; i++) {
        const RedactShape *shape = &g_array_index(shapes, RedactShape, i);
        gchar *replaced;

        if (shape->approval_only && (approval == NULL || approval->prose))
            continue;

        if (approval != NULL || shape->keeps_prefix) {
            RedactPass pass = { 0 };

            pass.approval = approval;
            pass.shape = shape;
            replaced = g_regex_replace_eval(shape->regex, work, -1, 0, 0,
                                            mask_match, &pass, NULL);
        } else {
            replaced = g_regex_replace_literal(shape->regex, work, -1, 0,
                                               "[REDACTED]", 0, NULL);
        }

        if (replaced == NULL) {
            g_free(work);
            return g_strdup(REDACT_UNCHECKED);
        }

        g_free(work);
        work = replaced;
    }

    return work;
}

gchar *
clawt_redact_secrets(const gchar *text)
{
    if (text == NULL)
        return NULL;

    return redact_text(text, NULL);
}

gchar *
clawt_redact_for_approval(const gchar *text, gboolean prose)
{
    return clawt_redact_for_approval_kinds(text, prose, NULL);
}

gchar *
clawt_redact_for_approval_kinds(const gchar *text, gboolean prose,
                                GPtrArray *kinds)
{
    ApprovalText kind;

    if (text == NULL)
        return NULL;

    kind.prose = prose;
    kind.passes_on = !prose && passes_text_on(text);
    kind.kinds = kinds;
    return redact_text(text, &kind);
}

/* A checksum or a commit, which is as long as a line of a key. */
static gboolean
is_hexadecimal(const gchar *p, const gchar *end)
{
    while (p < end && g_ascii_isxdigit(*p))
        p++;
    return p == end;
}

/* Lines a key may run to, and lines in a row that are not of one. */
#define REDACT_KEY_LINES      (2000)
#define REDACT_KEY_IDLE_LINES (8)

gchar *
clawt_redact_log_line(ClawtRedactLines *lines, const gchar *line)
{
    gchar *clean;
    const gchar *p;
    const gchar *end;
    GString *out;
    gboolean whole;

    g_return_val_if_fail(lines != NULL, NULL);

    if (line == NULL)
        return NULL;

    clean = clawt_redact_secrets(line);

    /* A key that begins here and does not end here. */
    for (p = line; (p = strstr(p, "-----BEGIN ")) != NULL; p++) {
        const gchar *rest = key_marker_end(p, "-----BEGIN ");

        if (rest == NULL)
            continue;

        /* With words after it, it is a mention and no key's first line. */
        rest = skip_key_separators(rest);
        for (end = rest; is_base64_char(*end); end++)
            ;
        lines->remaining = strstr(p, "-----END ") == NULL &&
            (*rest == '\0' || end - rest >= REDACT_KEY_LINE / 2)
            ? REDACT_KEY_LINES : 0;
        lines->idle = 0;
        return clean;
    }

    /* PuTTY's has no markers, and says how many lines it is. */
    p = strstr(line, "Private-Lines: ");
    if (p != NULL) {
        guint64 count = g_ascii_strtoull(p + strlen("Private-Lines: "), NULL,
                                         10);

        lines->remaining = (guint)MIN(count, REDACT_KEY_LINES - 1);
        lines->idle = 0;
        return clean;
    }

    if (lines->remaining == 0)
        return clean;

    if (strstr(line, "-----END ") != NULL) {
        lines->remaining = 0;
        return clean;
    }

    /*
     * Perhaps inside one.  Its lines arrive one call at a time, and nothing
     * about one says what it is, so the BEGIN line is what is remembered.
     * Other lines may fall between them -- standard error is on the same
     * ring -- and are left alone: a line of a key is all there is on its
     * line, or the last word of one that something put a name before.
     */
    end = clean + strlen(clean);
    while (end > clean && strchr(" \t\r\n\"',", end[-1]) != NULL)
        end--;
    if (end - clean >= 2 && end[-2] == '\\' && end[-1] == 'n')
        end -= 2;
    p = end;
    while (p > clean && is_base64_char(p[-1]))
        p--;
    whole = strspn(clean, " \t\"'") == (gsize)(p - clean);

    if (end > p && ((end - p >= REDACT_KEY_LINE && !is_hexadecimal(p, end) &&
                     (whole || lines->remaining < REDACT_KEY_LINES)) ||
                    (whole && lines->idle == 0 &&
                     lines->remaining < REDACT_KEY_LINES))) {
        out = g_string_new_len(clean, p - clean);
        g_string_append(out, "[REDACTED]");
        g_string_append(out, end);
        g_free(clean);
        lines->remaining--;
        lines->idle = 0;
        return g_string_free(out, FALSE);
    }

    if (++lines->idle >= REDACT_KEY_IDLE_LINES)
        lines->remaining = 0;

    return clean;
}

gboolean
clawt_is_valid_id(const gchar *id)
{
    const gchar *p;
    gsize length;

    if (id == NULL || *id == '\0')
        return FALSE;

    length = strlen(id);
    if (length > 64)
        return FALSE;

    /*
     * Ids become directory names, socket names and SQLite filenames.
     * Restricting the character set here means none of those call sites has
     * to escape anything, and "../etc" is rejected once rather than
     * defended against repeatedly.
     */
    for (p = id; *p != '\0'; p++) {
        if (g_ascii_islower(*p) || g_ascii_isdigit(*p) ||
            *p == '-' || *p == '_')
            continue;

        return FALSE;
    }

    /* Leading punctuation makes for confusing paths and unreadable output. */
    if (id[0] == '-' || id[0] == '_')
        return FALSE;

    return TRUE;
}

ClawtSenderKind
clawt_sender_kind_of(const gchar *sender)
{
    if (sender == NULL || g_strcmp0(sender, "user") == 0
        || g_strcmp0(sender, "routine") == 0 || g_strcmp0(sender, "trigger") == 0)
        return CLAWT_SENDER_OPERATOR;
    if (g_strcmp0(sender, "clawtilla") == 0)
        return CLAWT_SENDER_SYSTEM;
    if (g_str_has_prefix(sender, "fleet:"))
        return CLAWT_SENDER_REMOTE;
    if (strchr(sender, ':') != NULL)
        return CLAWT_SENDER_INTEGRATION;
    return CLAWT_SENDER_AGENT;
}

gboolean
clawt_sender_may_post_anywhere(const gchar *sender)
{
    /*
     * An integration (`grok:`, `venture:`) relays for the operator -- a
     * Grok job the operator asked for settles into the operator's own
     * room -- so it keeps the reach it has always had.  Another fleet
     * relays for nobody here.
     */
    switch (clawt_sender_kind_of(sender)) {
    case CLAWT_SENDER_OPERATOR:
    case CLAWT_SENDER_SYSTEM:
    case CLAWT_SENDER_INTEGRATION:
        return TRUE;
    case CLAWT_SENDER_AGENT:
    case CLAWT_SENDER_REMOTE:
        return FALSE;
    }
    return FALSE;
}

gboolean
clawt_agent_id_is_reserved(const gchar *id)
{
    /*
     * The sender names the routing rules key on.  "user" is how
     * is_operator_room() recognises the operator's own conversations;
     * "clawtilla" is how the system signs a settle notice, which the
     * drain then delivers with the exchange closed and the loop guard
     * passes unmeasured; "routine" and "trigger" are what automated
     * work sends as.  An agent claiming any of them would inherit that
     * treatment wholesale -- an agent called "clawtilla" whose every
     * message bypassed the loop guard is the sharpest of the four.
     * "rehearsal" is what a rehearsal's root task is delegated from and
     * reviewed by (daemon-rehearsal.c's REHEARSAL_SENDER): the fence,
     * the incident desk, the mirror and the plugins all read a task
     * whose origin is "rehearsal" as a rehearsal's, so a live agent of
     * that name would have its work fenced and hidden (security review
     * of #148, round 3).
     * Walked as a list here and nowhere else, so the next reserved
     * sender is added in one place.
     */
    static const gchar *reserved[] = {
        "user", "clawtilla", "routine", "trigger", "rehearsal", NULL
    };
    guint i;

    if (id == NULL)
        return FALSE;

    for (i = 0; reserved[i] != NULL; i++) {
        if (g_strcmp0(id, reserved[i]) == 0)
            return TRUE;
    }

    return FALSE;
}

gboolean
clawt_copy_tree(const gchar *source, const gchar *target, gboolean keep_git,
                guint *copied, GError **error)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *name;

    g_return_val_if_fail(source != NULL, FALSE);
    g_return_val_if_fail(target != NULL, FALSE);

    if (!clawt_ensure_dir(target, 0700, error))
        return FALSE;

    dir = g_dir_open(source, 0, error);

    if (dir == NULL)
        return FALSE;

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *from = g_build_filename(source, name, NULL);
        g_autofree gchar *to = g_build_filename(target, name, NULL);
        g_autoptr(GFile) from_file = NULL;
        g_autoptr(GFile) to_file = NULL;

        /*
         * The usual reason to copy a directory into somebody else\'s
         * tree is to take the contents and not the history, and a
         * nested repository inside a workspace surprises people much
         * later.
         */
        if (!keep_git && g_strcmp0(name, ".git") == 0)
            continue;

        if (g_file_test(from, G_FILE_TEST_IS_DIR) &&
            !g_file_test(from, G_FILE_TEST_IS_SYMLINK)) {
            if (!clawt_copy_tree(from, to, keep_git, copied, error))
                return FALSE;

            continue;
        }

        from_file = g_file_new_for_path(from);
        to_file = g_file_new_for_path(to);

        /*
         * NOFOLLOW_SYMLINKS: a link pointing outside the source would
         * otherwise pull in whatever it pointed at, which for a
         * workspace holding a link to ~/.ssh is not a copy anybody
         * asked for.
         */
        if (!g_file_copy(from_file, to_file,
                         G_FILE_COPY_OVERWRITE |
                         G_FILE_COPY_NOFOLLOW_SYMLINKS |
                         G_FILE_COPY_ALL_METADATA,
                         NULL, NULL, NULL, error))
            return FALSE;

        if (copied != NULL)
            (*copied)++;
    }

    return TRUE;
}

/* ── Removing what an agent owns ─────────────────────────────────── */

/*
 * The walk behind clawt_remove_tree(), with @path already expanded: every
 * path below the first is made of names read from a directory, and those
 * are never expanded.  A child called "$HOME" used to be looked for at
 * the home directory, found missing or refused as outside, and left the
 * directory above it not empty.
 */
static gboolean
remove_tree_literal(const gchar *path, const gchar *root, GError **error)
{
    g_autoptr(GDir) dir = NULL;
    g_autofree gchar *resolved = NULL;
    const gchar *name;

    /*
     * A symlink is unlinked, never followed.
     *
     * An imported workspace may *be* a symlink into somebody's own
     * directory -- that is what `agent import --link` makes -- and
     * resolving it below would carry this into that directory and then
     * refuse, because it is outside the root. So the link would neither
     * be removed nor be safe to remove: `agent rm --purge` failed on
     * exactly the agents where following the path would have been worst.
     *
     * The link's own *location* is what has to be inside the root, so
     * that is what is checked. Removing the link leaves the directory it
     * pointed at completely alone, which is the whole reason somebody
     * chose to link rather than copy.
     */
    if (g_file_test(path, G_FILE_TEST_IS_SYMLINK)) {
        g_autofree gchar *parent = g_path_get_dirname(path);
        g_autofree gchar *parent_resolved = canonicalize_literal(parent);
        g_autofree gchar *base = g_path_get_basename(path);
        g_autofree gchar *link_in_place = NULL;

        if (parent_resolved == NULL ||
            !clawt_path_is_within(parent_resolved, root)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "refusing to remove '%s': it is not inside '%s'",
                        path, root);
            return FALSE;
        }

        link_in_place = g_build_filename(parent_resolved, base, NULL);

        if (g_unlink(link_in_place) != 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "could not remove the link '%s': %s",
                        path, g_strerror(errno));
            return FALSE;
        }

        return TRUE;
    }

    /*
     * Refused before anything is touched, and refused on the
     * *canonical* path -- a symlink or a `..` inside a configured
     * workspace root would otherwise carry this somewhere nobody meant.
     */
    resolved = canonicalize_literal(path);

    if (resolved == NULL || !clawt_path_is_within(resolved, root)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "refusing to remove '%s': it is not inside '%s'",
                    path, root);
        return FALSE;
    }

    /* Asked for it gone, and it is gone. */
    if (!g_file_test(resolved, G_FILE_TEST_EXISTS))
        return TRUE;

    if (!g_file_test(resolved, G_FILE_TEST_IS_DIR)) {
        if (g_unlink(resolved) != 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "could not remove '%s': %s", resolved,
                        g_strerror(errno));
            return FALSE;
        }

        return TRUE;
    }

    dir = g_dir_open(resolved, 0, error);

    if (dir == NULL)
        return FALSE;

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *child = g_build_filename(resolved, name, NULL);

        /*
         * The child is checked against the same root rather than against
         * its parent: a symlink pointing out of the tree is the case
         * this exists for, and it is only visible from the root.
         */
        if (!remove_tree_literal(child, root, error))
            return FALSE;
    }

    g_clear_pointer(&dir, g_dir_close);

    if (g_rmdir(resolved) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not remove '%s': %s", resolved,
                    g_strerror(errno));
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_remove_tree(const gchar *path, const gchar *root, GError **error)
{
    g_autofree gchar *expanded = NULL;

    g_return_val_if_fail(path != NULL, FALSE);
    g_return_val_if_fail(root != NULL, FALSE);

    expanded = clawt_expand_path(path);

    return remove_tree_literal(expanded, root, error);
}

const gchar *
clawt_color_ink(const gchar *hex)
{
    guint8 channel[3];
    gsize digits;
    gsize i;
    gdouble luminance;

    if (hex == NULL || hex[0] != '#')
        return NULL;

    digits = strlen(hex + 1);

    if (digits != 3 && digits != 6)
        return NULL;

    for (i = 0; i < digits; i++) {
        if (!g_ascii_isxdigit(hex[1 + i]))
            return NULL;
    }

    for (i = 0; i < 3; i++) {
        if (digits == 3) {
            gint v = g_ascii_xdigit_value(hex[1 + i]);

            channel[i] = (guint8)(v * 17);
        } else {
            channel[i] = (guint8)(g_ascii_xdigit_value(hex[1 + i * 2]) * 16 +
                                  g_ascii_xdigit_value(hex[2 + i * 2]));
        }
    }

    /*
     * The sRGB relative luminance WCAG uses, without the gamma
     * expansion.  The linearised form is more correct and the two
     * disagree only well away from the 0.5 boundary this compares
     * against, so the simpler one is used and said to be simpler rather
     * than presented as the real formula.
     */
    luminance = (0.2126 * channel[0] + 0.7152 * channel[1] +
                 0.0722 * channel[2]) / 255.0;

    return (luminance > 0.55) ? "#000000" : "#ffffff";
}

/*
 * The derived tones, mid-weight so white initials read on every one of
 * them (each is below clawt_color_ink()'s boundary), and far enough
 * apart in hue that two agents a tone apart are told apart at a glance.
 */
static const gchar *const avatar_tones[CLAWT_AVATAR_TONES] = {
    "#3584e4",  /* blue */
    "#26a269",  /* green */
    "#c64600",  /* orange */
    "#9141ac",  /* purple */
    "#1f7f8f",  /* teal */
    "#a51d2d",  /* red */
    "#865e3c",  /* brown */
    "#5e5c64"   /* slate */
};

guint
clawt_avatar_tone(const gchar *agent_id, const gchar *name)
{
    const gchar *key;
    guint32 hash;

    /*
     * The id first, whenever there is one: it is the one thing every
     * caller holds, and the display name is not (a transcript knows a
     * sender by id).  g_str_hash() is djb2, the same in every process
     * and every client, which is the property that matters here.
     */
    key = (agent_id != NULL && *agent_id != '\0') ? agent_id : name;

    if (key == NULL || *key == '\0')
        return 0;

    /*
     * Mixed before the modulo.  djb2's low bits follow the last byte too
     * closely: "alpha", "beta", "delta" and "epsilon" all landed on one
     * tone of six, which is the opposite of what a tone is for.
     */
    hash = g_str_hash(key);
    hash ^= hash >> 16;
    hash *= 0x45d9f3bU;
    hash ^= hash >> 16;
    hash *= 0x45d9f3bU;
    hash ^= hash >> 16;

    return hash % CLAWT_AVATAR_TONES;
}

const gchar *
clawt_avatar_tone_color(guint tone)
{
    return avatar_tones[tone % CLAWT_AVATAR_TONES];
}

const gchar *
clawt_avatar_color(const gchar *agent_id, const gchar *name,
                   const gchar *configured)
{
    /* clawt_color_ink() is also the validation of a typed colour */
    if (clawt_color_ink(configured) != NULL)
        return configured;

    return clawt_avatar_tone_color(clawt_avatar_tone(agent_id, name));
}

gchar *
clawt_task_list_caption(gint64   since,
                        gboolean kept,
                        gint64   retention_days,
                        gint64   now)
{
    g_autofree gchar *how_long = NULL;

    /*
     * A daemon with no task store -- one older than tasks.db, or one
     * whose file would not open -- still empties these lists on a
     * restart, and saying otherwise would be the lie this caption was
     * written to stop.
     */
    if (!kept)
        return clawt_held_since_caption(since, now);

    how_long = retention_days > 0
        ? g_strdup_printf("for %" G_GINT64_FORMAT " day%s", retention_days,
                          retention_days == 1 ? "" : "s")
        : g_strdup("with no age limit");

    return g_strdup_printf(
        "Tasks still open, and those that finished in the last day. Every "
        "task is kept %s with a record of what happened to it, across "
        "restarts; older ones are in the history (clawtilla task list "
        "--history).", how_long);
}

gchar *
clawt_task_list_reply_caption(JsonObject *reply, gint64 now)
{
    gint64 omitted = clawt_ipc_payload_int(reply, "omitted", 0);
    const gchar *next = clawt_ipc_payload_string(reply, "next");
    g_autofree gchar *caption = clawt_task_list_caption(
        clawt_ipc_payload_int(reply, "since", 0),
        clawt_ipc_payload_boolean(reply, "kept", FALSE),
        clawt_ipc_payload_int(reply, "retention_days", 0), now);

    if (omitted <= 0)
        return g_steal_pointer(&caption);

    return g_strdup_printf(
        "%s %" G_GINT64_FORMAT " older %s left out, because the list was too "
        "big for one reply (clawtilla task list%s%s shows %s).",
        caption, omitted, omitted == 1 ? "task is" : "tasks are",
        next != NULL ? " --before " : "", next != NULL ? next : "",
        omitted == 1 ? "it" : "them");
}

gchar *
clawt_held_since_caption(gint64 since, gint64 now)
{
    static const gchar tail[] =
        "Tasks and problems are held in memory, so a daemon restart clears "
        "this list; what the work said and produced stays in the room "
        "transcripts, and each team's reports in its Problems to look at "
        "room.";
    g_autoptr(GDateTime) started = NULL;
    g_autoptr(GDateTime) today = NULL;
    g_autofree gchar *clock = NULL;

    if (since <= 0)
        return g_strdup_printf("Since the daemon last started. %s", tail);

    started = g_date_time_new_from_unix_local(since);
    today = g_date_time_new_from_unix_local(now > 0 ? now : since);

    if (started == NULL || today == NULL)
        return g_strdup_printf("Since the daemon last started. %s", tail);

    clock = g_date_time_format(started, "%H:%M");

    /* The day only when it is not today: "at 09:14" is the common case. */
    if (g_date_time_get_year(started) == g_date_time_get_year(today) &&
        g_date_time_get_day_of_year(started) ==
            g_date_time_get_day_of_year(today))
        return g_strdup_printf("Since the daemon started at %s. %s", clock,
                               tail);

    {
        g_autofree gchar *day = g_date_time_format(started, "%-d %b");

        return g_strdup_printf("Since the daemon started on %s at %s. %s",
                               day, clock, tail);
    }
}

gchar *
clawt_time_ago_label(gint64 timestamp, gint64 now)
{
    gint64 seconds = (now - timestamp) / G_USEC_PER_SEC;

    if (seconds < 60)
        return g_strdup("just now");

    if (seconds < 3600)
        return g_strdup_printf("%" G_GINT64_FORMAT "m ago", seconds / 60);

    if (seconds < 86400)
        return g_strdup_printf("%" G_GINT64_FORMAT "h ago", seconds / 3600);

    return g_strdup_printf("%" G_GINT64_FORMAT "d ago", seconds / 86400);
}

gchar *
clawt_time_until_label(
	gint64 timestamp,
	gint64 now
){
	gint64 seconds = (timestamp - now) / G_USEC_PER_SEC;

	if (timestamp <= now)
		return g_strdup("now");

	if (seconds < 60)
		return g_strdup("in <1m");

	if (seconds < 3600)
		return g_strdup_printf("in %" G_GINT64_FORMAT "m", seconds / 60);

	if (seconds < 86400)
		return g_strdup_printf("in %" G_GINT64_FORMAT "h", seconds / 3600);

	return g_strdup_printf("in %" G_GINT64_FORMAT "d", seconds / 86400);
}

gchar *
clawt_wait_schedule_label(
	gint64 last_check_at,
	gint64 next_check_at,
	gint64 expires_at,
	gint64 now
){
	g_autofree gchar *next = clawt_time_until_label(next_check_at, now);
	g_autofree gchar *expires = clawt_time_until_label(expires_at, now);

	if (last_check_at <= 0)
		return g_strdup_printf("not checked yet \302\267 first check %s "
		                       "\302\267 expires %s", next, expires);

	{
		g_autofree gchar *last = clawt_time_ago_label(last_check_at, now);

		return g_strdup_printf("checked %s \302\267 next check %s "
		                       "\302\267 expires %s", last, next, expires);
	}
}

/* ── Process trees ───────────────────────────────────────────────── */

GPid
clawt_process_parent_of(GPid pid)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    const gchar *line;

    if (pid <= 0)
        return 0;

    path = g_strdup_printf("/proc/%d/status", (gint)pid);

    if (!g_file_get_contents(path, &contents, NULL, NULL))
        return 0;

    /*
     * `status` rather than `stat`, because the comm field in `stat` is
     * wrapped in brackets and may contain both `)` and spaces -- so a
     * field split of it reads the wrong column for any process whose
     * name has one, which is every shell one-liner an agent runs.
     */
    line = strstr(contents, "\nPPid:");

    if (line == NULL)
        return 0;

    return (GPid)g_ascii_strtoll(line + strlen("\nPPid:"), NULL, 10);
}

gboolean
clawt_process_is_descendant_of(GPid pid, GPid root)
{
    guint hops;

    if (pid <= 0 || root <= 0 || pid == root)
        return FALSE;

    /*
     * Bounded, because the walk is over a tree read from /proc one
     * process at a time and nothing guarantees the snapshot is
     * consistent: a reparent between two reads could in principle be
     * seen as a cycle, and an unbounded loop here would hang the daemon
     * rather than answer wrongly.
     */
    for (hops = 0; hops < 64; hops++) {
        pid = clawt_process_parent_of(pid);

        if (pid == root)
            return TRUE;

        /* 1 is init, and 0 means the process went away mid-walk. */
        if (pid <= 1)
            return FALSE;
    }

    return FALSE;
}

gboolean
clawt_process_has_exited(GPid pid)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    const gchar *line;

    if (pid <= 0)
        return TRUE;

    path = g_strdup_printf("/proc/%d/status", (gint)pid);

    /* Gone already, or never there: either way nothing is left to stop. */
    if (!g_file_get_contents(path, &contents, NULL, NULL))
        return TRUE;

    line = strstr(contents, "\nState:");

    if (line == NULL)
        return TRUE;

    line += strlen("\nState:");

    while (*line == ' ' || *line == '\t')
        line++;

    /*
     * Z is a zombie: exited, waiting for its parent to reap it.  X is
     * the instant after, which /proc can briefly show.  Everything else
     * -- running, sleeping, stopped, in disk wait -- is a process a
     * signal can still end.
     */
    return *line == 'Z' || *line == 'X';
}

/*
 * Depth-first pre-order: a parent is appended before everything below
 * it, so reversing the result puts every descendant before its parent.
 */
static void
collect_children(GPid parent, GArray *out, guint depth)
{
    g_autoptr(GDir) proc = NULL;
    const gchar *name;

    /*
     * A tree deeper than this is a runaway rather than an agent's work,
     * and the recursion is on the daemon's own stack.
     */
    if (depth > 32)
        return;

    proc = g_dir_open("/proc", 0, NULL);

    if (proc == NULL)
        return;

    while ((name = g_dir_read_name(proc)) != NULL) {
        GPid pid;

        if (!g_ascii_isdigit(name[0]))
            continue;

        pid = (GPid)g_ascii_strtoll(name, NULL, 10);

        if (pid <= 1 || pid == parent)
            continue;

        if (clawt_process_parent_of(pid) != parent)
            continue;

        g_array_append_val(out, pid);
        collect_children(pid, out, depth + 1);
    }
}

GArray *
clawt_process_descendants(GPid root)
{
    GArray *found = g_array_new(FALSE, FALSE, sizeof(GPid));
    GArray *ordered;
    guint i;

    if (root <= 1)
        return found;

    collect_children(root, found, 0);

    /*
     * Reversed, so the deepest process is signalled first.  Killing a
     * parent before its children hands those children to init, and they
     * are then no longer reachable from @root at all -- an agent's stop
     * would leave the compiler it had launched running for ever.
     */
    ordered = g_array_sized_new(FALSE, FALSE, sizeof(GPid), found->len);

    for (i = found->len; i > 0; i--)
        g_array_append_val(ordered, g_array_index(found, GPid, i - 1));

    g_array_unref(found);

    return ordered;
}

/*
 * The shell construct a command is relying on and will not get.
 *
 * Both routes to clawtilla_computer_exec hand a command line to
 * g_shell_parse_argv() and then spawn the result directly.  That applies
 * shell *lexing* -- quote removal and word splitting -- and no shell
 * *semantics*, so `;`, `&&`, `|`, redirections, backquotes, `$(...)` and
 * `$VAR` all survive as ordinary characters in argv and are handed to
 * the program as literal text.
 *
 * The failure is the bad kind.  Nothing errors: the command runs, exits
 * 0, and prints the rest of the line back.  `echo "whoami=$(whoami)"; for
 * p in ...; do ...; done` came back with the loop printed verbatim and
 * $(whoami) unexpanded, which from the agent's side reads as a command
 * that ran and produced strange output rather than as a command that was
 * never a command.  Confinement is why there is no shell -- the sandbox
 * inspects the translated argv -- so the answer is to say so, loudly,
 * rather than to wrap it.
 *
 * Scanned on the raw string rather than on the parsed argv, because
 * after lexing the quotes are gone and `grep 'a|b' f` is
 * indistinguishable from `a | b`.  Quoting is exactly what separates a
 * character somebody meant literally from one they expected a shell to
 * act on, so it has to be read before it is discarded.
 *
 * Globs are deliberately *not* flagged.  An unquoted `*.log` reaches the
 * program unchanged, which is sometimes what the program wanted; a
 * refusal there would break commands that work today.
 */
gchar *
clawt_command_shell_syntax_refusal(const gchar *command)
{
    const gchar *found = NULL;
    const gchar *p;
    gchar quote = '\0';

    if (command == NULL)
        return NULL;

    for (p = command; *p != '\0' && found == NULL; p++) {
        if (quote == '\'') {
            /* Single quotes protect everything, including a backslash. */
            if (*p == '\'')
                quote = '\0';
            continue;
        }

        if (*p == '\\') {
            /* An escaped character is literal wherever it appears. */
            if (p[1] != '\0')
                p++;
            continue;
        }

        if (quote == '"') {
            if (*p == '"')
                quote = '\0';
            else if (*p == '`')
                found = "a `backquoted command`";
            else if (*p == '$' && p[1] == '(')
                found = "a $(...) command substitution";
            else if (*p == '$' && (p[1] == '{' || g_ascii_isalpha(p[1]) ||
                                   p[1] == '_'))
                found = "a $VAR reference";

            continue;
        }

        switch (*p) {
        case '\'':
        case '"':
            quote = *p;
            break;
        case ';':
            found = "a ; between commands";
            break;
        case '|':
            found = "a pipe";
            break;
        case '&':
            found = "an & or &&";
            break;
        case '<':
        case '>':
            found = "a redirection";
            break;
        case '\n':
            found = "a line break between commands";
            break;
        case '`':
            found = "a `backquoted command`";
            break;
        case '$':
            if (p[1] == '(')
                found = "a $(...) command substitution";
            else if (p[1] == '{' || g_ascii_isalpha(p[1]) || p[1] == '_')
                found = "a $VAR reference";
            break;
        default:
            break;
        }
    }

    if (found == NULL)
        return NULL;

    /*
     * The remedy is named because a refusal an agent cannot act on is a
     * refusal it will retry in the same shape.  bash -c keeps the
     * sandbox honest: clawt_sandbox_check_argv() re-parses the nested
     * command line and inspects that too, so this is a supported route
     * rather than a way around confinement.
     */
    return g_strdup_printf(
        "That command contains %s, and this does not run commands through "
        "a shell -- it splits the line into arguments and runs the program "
        "directly. Pipes, redirections, ;, &&, backquotes, $(...) and "
        "$VAR would all arrive as literal text and the command would "
        "appear to succeed while doing nothing you asked for. Run it as: "
        "bash -c \"<the whole command line>\"", found);
}

GStrv
clawt_command_line_split(const gchar *line, GError **error)
{
    g_autofree gchar *refusal = NULL;
    g_autoptr(GError) local = NULL;
    gchar **argv = NULL;
    const gchar *p;

    /* Blank is "no command", which a text field has no other way to say. */
    for (p = line; p != NULL && *p != '\0' && g_ascii_isspace(*p); p++)
        ;

    if (p == NULL || *p == '\0')
        return g_new0(gchar *, 1);

    /*
     * Checked on the raw text, before the quotes are gone: after
     * lexing, `x 'a|b'` and `x a | b` are the same words, and only the
     * quoting says whether the pipe was meant as a pipe.
     */
    refusal = clawt_command_shell_syntax_refusal(line);

    if (refusal != NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            refusal);
        return NULL;
    }

    if (!g_shell_parse_argv(line, NULL, &argv, &local)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "that command line could not be split into words: %s",
                    local->message);
        return NULL;
    }

    return argv;
}

gchar *
clawt_command_line_join(const gchar * const *argv)
{
    g_autoptr(GString) out = g_string_new(NULL);
    gsize i;

    for (i = 0; argv != NULL && argv[i] != NULL; i++) {
        const gchar *word = argv[i];
        const gchar *p;
        gboolean plain = (*word != '\0');

        /*
         * Quoted only when it has to be, so a MAC address or a path reads
         * as itself; anything outside this set could change meaning when
         * the line is split again.
         */
        for (p = word; *p != '\0' && plain; p++)
            if (!g_ascii_isalnum(*p) && strchr("-_./:=@,+%", *p) == NULL)
                plain = FALSE;

        if (i > 0)
            g_string_append_c(out, ' ');

        if (plain) {
            g_string_append(out, word);
        } else {
            g_autofree gchar *quoted = g_shell_quote(word);

            g_string_append(out, quoted);
        }
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}

gboolean
clawt_log_level_permits(ClawtLogLevel  ceiling,
                        GLogLevelFlags level)
{
    /*
     * Initialised, even though the switch below is exhaustive: GCC
     * cannot prove an enum-typed *parameter* only ever holds declared
     * members, so a release build warns, and this project's builds have
     * to be warning-free.
     *
     * The initialiser is the most permissive level rather than the
     * quietest, so a member the switch has not been taught about writes
     * too much rather than silently writing nothing. -Wswitch still
     * names it at compile time, which is the check that actually
     * catches it.
     */
    GLogLevelFlags bound = G_LOG_LEVEL_DEBUG;

    /*
     * The ceiling as a GLib flag. Written as a switch with no default:
     * -Wswitch names a ClawtLogLevel added later rather than letting it
     * fall through to whatever the last case happened to leave behind.
     */
    switch (ceiling) {
    case CLAWT_LOG_ERROR:
        /*
         * G_LOG_LEVEL_CRITICAL, not G_LOG_LEVEL_ERROR.
         *
         * GLib's G_LOG_LEVEL_ERROR is the *fatal* one -- it aborts the
         * process -- and g_critical() is what an ordinary failure is
         * logged at.  Bounding at ERROR would therefore mean `error`
         * kept only the messages printed on the way to a crash and
         * dropped every failure the daemon survived, which is the
         * opposite of "only failures" and would be invisible: the
         * setting would look like it was working.
         */
        bound = G_LOG_LEVEL_CRITICAL;
        break;
    case CLAWT_LOG_WARNING:
        bound = G_LOG_LEVEL_WARNING;
        break;
    case CLAWT_LOG_INFO:
        bound = G_LOG_LEVEL_INFO;
        break;
    case CLAWT_LOG_DEBUG:
        bound = G_LOG_LEVEL_DEBUG;
        break;
    }

    level &= G_LOG_LEVEL_MASK;

    /*
     * Anything that is not one of the four is passed through. Testing
     * for membership rather than comparing straight away is what keeps
     * a custom level from being judged against a scale it is not on.
     */
    if (level != G_LOG_LEVEL_ERROR &&
        level != G_LOG_LEVEL_CRITICAL &&
        level != G_LOG_LEVEL_WARNING &&
        level != G_LOG_LEVEL_MESSAGE &&
        level != G_LOG_LEVEL_INFO &&
        level != G_LOG_LEVEL_DEBUG)
        return TRUE;

    /* Lower is more severe, so "at or above the ceiling" is a <=. */
    return level <= bound;
}

/**
 * clawt_clip_line:
 * @value: (nullable): the text
 * @limit: how many characters to keep
 *
 * Clips a field to @limit characters, on a character boundary.
 *
 * These fields come out of clawtilla.yaml, and with an imported team
 * they were written by somebody who is not the operator.  They are being
 * interpolated into a prompt the agent treats as trustworthy, so the one
 * thing that must not be possible is a description long enough to be the
 * rest of the prompt.
 *
 * g_utf8_offset_to_pointer() rather than a byte count: a cut in the
 * middle of a sequence produces a replacement character in the middle of
 * a name, which reads as data corruption rather than as a clip.
 *
 * Returns: (transfer full) (nullable): one clipped line, or %NULL when
 *   @value is empty
 */
gchar *
clawt_clip_line(const gchar *value, glong limit)
{
    g_autofree gchar *line = NULL;
    const gchar *newline;

    if (value == NULL || *value == '\0')
        return NULL;

    /*
     * One line each. A description with a newline in it would otherwise
     * break the one-agent-per-line shape the listing promises, and a
     * reader -- model or person -- would take the second line for
     * another agent.
     */
    newline = strchr(value, '\n');
    line = (newline != NULL) ? g_strndup(value, (gsize)(newline - value))
                             : g_strdup(value);
    g_strstrip(line);

    if (*line == '\0')
        return NULL;

    if (g_utf8_strlen(line, -1) <= limit)
        return g_steal_pointer(&line);

    {
        const gchar *end = g_utf8_offset_to_pointer(line, limit);
        g_autofree gchar *cut = g_strndup(line, (gsize)(end - line));

        g_strchomp(cut);
        return g_strdup_printf("%s...", cut);
    }
}

/**
 * clawt_navigation_matches:
 * @query: (nullable): space-separated search terms
 * @text: (nullable): the destination name, identifier and context
 *
 * Match word prefixes without case sensitivity, including ASCII
 * transliterations of accented names. Both clients use the same rule.
 *
 * Returns: %TRUE when every query term matches, or the query is empty
 */
gboolean
clawt_navigation_matches(const gchar *query, const gchar *text)
{
	g_autofree gchar *trimmed = g_strdup(query != NULL ? query : "");

	g_strstrip(trimmed);
	return *trimmed == '\0' ||
		(text != NULL && g_str_match_string(trimmed, text, TRUE));
}

/**
 * clawt_variant_new_string_lossy:
 * @value: (nullable): text from anywhere; %NULL reads as ""
 *
 * g_variant_new_string() for text nobody has promised is UTF-8.  It
 * refuses invalid bytes with a critical and returns %NULL, so a key built
 * into an a{sv} silently vanishes.  Invalid sequences become U+FFFD here.
 *
 * Returns: (transfer floating): a string #GVariant
 */
GVariant *
clawt_variant_new_string_lossy(const gchar *value)
{
	if (value == NULL)
		return g_variant_new_string("");

	if (g_utf8_validate(value, -1, NULL))
		return g_variant_new_string(value);

	return g_variant_new_take_string(g_utf8_make_valid(value, -1));
}

/**
 * clawt_utf8_cap:
 * @text: (nullable): text from anywhere; %NULL reads as ""
 * @cap: how many bytes to keep at most
 *
 * Makes @text valid UTF-8, then keeps at most @cap bytes of it, cut on a
 * character boundary.  Made valid first because U+FFFD is three bytes and
 * repairing after the cut could run past @cap.
 *
 * Returns: (transfer full): valid UTF-8 of at most @cap bytes
 */
gchar *
clawt_utf8_cap(const gchar *text, gsize cap)
{
	g_autofree gchar *valid = NULL;

	valid = g_utf8_make_valid(text != NULL ? text : "", -1);

	if (strlen(valid) <= cap)
		return g_steal_pointer(&valid);

	while (cap > 0 && ((guchar)valid[cap] & 0xc0) == 0x80)
		cap--;

	return g_strndup(valid, cap);
}

/**
 * clawt_utf8_from_bytes:
 * @data: (array length=length) (element-type guint8): bytes as received
 * @length: how many bytes
 *
 * Received bytes as a string: it ends at the first NUL, as g_strndup()
 * does, and invalid sequences become U+FFFD.
 *
 * Returns: (transfer full): valid UTF-8
 */
gchar *
clawt_utf8_from_bytes(const void *data, gsize length)
{
	g_autofree gchar *raw = g_strndup(data, length);

	return g_utf8_make_valid(raw, -1);
}

gboolean
clawt_copy_file(const gchar  *source,
                const gchar  *destination,
                GError      **error)
{
    g_autoptr(GFile) from = NULL;
    g_autoptr(GFile) to = NULL;
    g_autofree gchar *target = NULL;

    g_return_val_if_fail(source != NULL, FALSE);
    g_return_val_if_fail(destination != NULL, FALSE);

    if (g_file_test(source, G_FILE_TEST_IS_DIR)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "%s is a directory; cp copies one file -- pack a "
                    "directory into an archive first", source);
        return FALSE;
    }

    if (g_file_test(destination, G_FILE_TEST_IS_DIR)) {
        g_autofree gchar *name = g_path_get_basename(source);

        target = g_build_filename(destination, name, NULL);
    } else {
        target = g_strdup(destination);
    }

    from = g_file_new_for_path(source);
    to = g_file_new_for_path(target);

    return g_file_copy(from, to,
                       G_FILE_COPY_OVERWRITE | G_FILE_COPY_NOFOLLOW_SYMLINKS,
                       NULL, NULL, NULL, error);
}

/**
 * clawt_number_to_text:
 * @value: a number
 *
 * The shortest text that reads back as @value, with a "." whatever the
 * locale: 12345.67 is "12345.67" and 5.0 is "5".  For a number put in a
 * field somebody may save again.  "%g" keeps six digits, so a budget of
 * 12345.67 went back as 12345.7 when only the project's name was edited.
 *
 * Returns: (transfer full): the text
 */
gchar *
clawt_number_to_text(gdouble value)
{
    gchar text[G_ASCII_DTOSTR_BUF_SIZE];

    /* fifteen digits are always exact as typed; seventeen always read back */
    g_ascii_formatd(text, sizeof(text), "%.15g", value);

    if (g_ascii_strtod(text, NULL) != value)
        g_ascii_dtostr(text, sizeof(text), value);

    return g_strdup(text);
}
