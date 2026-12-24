/*
 * clawt-computer-files.c - Reading, writing and searching files inside a computer
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "computer/clawt-computer-files-private.h"
#include "computer/clawt-computer-files.h"

#include <string.h>

/*
 * The scripts.  Each runs as `sh -c SCRIPT sh ARG...`, so a path is "$1"
 * and never part of the script text.  None may contain a "/": the host
 * backend's argument scan reads every word with a slash in it as a path
 * to check against the agent's boundary, and a script is one word.  A
 * newline is fine; the scan tokenises the script with
 * g_shell_parse_argv(), which needs it to quote properly, and these do.
 */

/*
 * Read: the line count first (sed's `$=` counts a last line with no
 * newline, which `wc -l` does not), then lines $2..$3.  Exit 3, 4 and 5
 * are this script's own refusals, each with a sentence on stderr.
 */
static const gchar READ_SCRIPT[] =
    "f=$1; "
    "[ -e \"$f\" ] || { echo \"$f does not exist\" >&2; exit 3; }; "
    "[ -d \"$f\" ] && { echo \"$f is a directory: list it with "
    "clawtilla_computer_glob\" >&2; exit 4; }; "
    "[ -r \"$f\" ] || { echo \"$f cannot be read\" >&2; exit 5; }; "
    "n=$(sed -n '$=' \"$f\"); echo \"${n:-0}\"; "
    "sed -n \"$2,$3p\" \"$f\"";

/*
 * Write: the directory made if it is missing, then stdin into the file.
 * `cat >` keeps an existing file's mode and owner.
 */
static const gchar WRITE_SCRIPT[] =
    "d=$(dirname -- \"$1\") && mkdir -p -- \"$d\" && cat > \"$1\"";

/*
 * The whole file, exactly, for an edit: a final `x` after it, so a
 * backend that trimmed trailing whitespace from a command's output could
 * not quietly drop the file's last newline -- the `x` would be missing
 * and the edit refused, rather than the file changed.  Then its size,
 * because a byte that is not UTF-8 arrives here as U+FFFD: without a
 * count to hold it against, the edit would write that back over it.
 */
static const gchar SLURP_SCRIPT[] =
    "[ -f \"$1\" ] || { echo \"$1 is not a file\" >&2; exit 3; }; "
    "cat -- \"$1\" && printf x && wc -c < \"$1\"";

/*
 * Glob: bash's globstar when there is a bash, which is the real thing
 * (sorted, `**` crossing directories, no hidden files unless named);
 * every file under the directory otherwise, for this side to filter.
 * The first line says which.  $2 is the pattern made absolute under $1,
 * so the host backend's scan checks it as the path it is and every
 * match comes back whole.  nullglob drops a pattern with a wildcard that
 * matches nothing, and leaves a plain name alone whether or not there is
 * such a file, so each one is looked at before it is printed (-L for a
 * link that leads nowhere, which is still there).
 */
static const gchar GLOB_SCRIPT[] =
    "[ -d \"$1\" ] || { echo \"$1 is not a directory\" >&2; exit 3; }; "
    "b=$(command -v bash); "
    "if [ -n \"$b\" ]; then echo glob; exec \"$b\" -O globstar -O nullglob "
    "-c 'IFS=; for f in $1; do if [ -e \"$f\" ] || [ -L \"$f\" ]; then "
    "printf \"%s\\n\" \"$f\"; fi; done' bash \"$2\"; "
    "fi; echo find; exec find \"$1\" -type f";

/*
 * Grep: ripgrep if the computer has it, grep -r otherwise.  $1 is the
 * file-name glob or empty, $2 the pattern, $3 where; the rest are flags
 * both understand (-i -l -C N).  The first three reach the tool only as
 * the value of an option or after `--`, whatever they say.
 */
static const gchar GREP_SCRIPT[] =
    "g=$1; p=$2; w=$3; shift 3; r=$(command -v rg); "
    "if [ -n \"$r\" ]; then "
    "if [ -n \"$g\" ]; then exec \"$r\" --no-heading --color never -n "
    "-g \"$g\" \"$@\" -e \"$p\" -- \"$w\"; fi; "
    "exec \"$r\" --no-heading --color never -n \"$@\" -e \"$p\" "
    "-- \"$w\"; fi; "
    "if [ -n \"$g\" ]; then exec grep -r -n -I --include=\"$g\" \"$@\" "
    "-e \"$p\" -- \"$w\"; fi; "
    "exec grep -r -n -I \"$@\" -e \"$p\" -- \"$w\"";

/* ── What their arguments are ────────────────────────────────────── */

ClawtFileWord
clawt_computer_files_classify(const gchar * const *argv, gsize index)
{
    const gchar *script;
    gsize i;

    /* Exactly what run_script() builds, and nothing that resembles it. */
    for (i = 0; i < 4; i++)
        if (argv[i] == NULL)
            return CLAWT_FILE_WORD_COMMAND;

    if (index < 4 || g_strcmp0(argv[0], "sh") != 0 ||
        g_strcmp0(argv[1], "-c") != 0 || g_strcmp0(argv[3], "sh") != 0)
        return CLAWT_FILE_WORD_COMMAND;

    script = argv[2];

    if (g_strcmp0(script, GREP_SCRIPT) == 0) {
        if (index <= 5)
            return CLAWT_FILE_WORD_TEXT;

        /* The flags after it go to the tool as they are. */
        return (index == 6) ? CLAWT_FILE_WORD_PATH : CLAWT_FILE_WORD_COMMAND;
    }

    if (g_strcmp0(script, READ_SCRIPT) == 0 ||
        g_strcmp0(script, WRITE_SCRIPT) == 0 ||
        g_strcmp0(script, SLURP_SCRIPT) == 0)
        return (index == 4) ? CLAWT_FILE_WORD_PATH : CLAWT_FILE_WORD_COMMAND;

    if (g_strcmp0(script, GLOB_SCRIPT) == 0)
        return (index <= 5) ? CLAWT_FILE_WORD_PATH : CLAWT_FILE_WORD_COMMAND;

    return CLAWT_FILE_WORD_COMMAND;
}

/* ── Running one ─────────────────────────────────────────────────── */

/*
 * Runs @script with @args after it, with @input on stdin when it is not
 * %NULL.  A command that could not be run at all is the GError; one that
 * ran and failed is the result, for the caller to read.
 */
static ClawtExecResult *
run_script(ClawtComputer        *self,
           const gchar          *script,
           const gchar * const  *args,
           const gchar          *input,
           GCancellable         *cancellable,
           GError              **error)
{
    g_autoptr(GPtrArray) argv = g_ptr_array_new();
    guint i;

    g_ptr_array_add(argv, (gpointer)"sh");
    g_ptr_array_add(argv, (gpointer)"-c");
    g_ptr_array_add(argv, (gpointer)script);
    g_ptr_array_add(argv, (gpointer)"sh");
    for (i = 0; args[i] != NULL; i++)
        g_ptr_array_add(argv, (gpointer)args[i]);
    g_ptr_array_add(argv, NULL);

    if (input != NULL)
        return clawt_computer_exec_input(self,
                                         (const gchar * const *)argv->pdata,
                                         NULL, input,
                                         CLAWT_COMPUTER_FILES_TIMEOUT_SECONDS,
                                         cancellable, error);

    return clawt_computer_exec(self, (const gchar * const *)argv->pdata, NULL,
                               CLAWT_COMPUTER_FILES_TIMEOUT_SECONDS,
                               cancellable, error);
}

/*
 * A failed command as an error: its stderr when it said anything, which
 * for the scripts' own refusals is the whole sentence.
 */
static void
set_failed(GError **error, const gchar *what, ClawtExecResult *result)
{
    g_autofree gchar *said = g_strdup(clawt_exec_result_get_stderr(result));

    g_strstrip(said);
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_EXEC, "%s: %s", what,
                *said != '\0' ? said : "the command failed and said nothing");
}

/* "path: " in front of a failure to run at all. */
static void
prefix_path(GError **error, const gchar *verb, const gchar *path)
{
    if (error != NULL && *error != NULL)
        g_prefix_error(error, "%s %s: ", verb, path);
}

/*
 * The listing's page: lines [@offset, @offset + @limit) of @text, and a
 * closing note when there is more either side.  Shared by glob and grep,
 * which page the same way.
 */
static gchar *
page_lines(const gchar *text, guint offset, guint limit, gboolean truncated,
           const gchar *noun)
{
    g_auto(GStrv) lines = g_strsplit(text != NULL ? text : "", "\n", -1);
    g_autoptr(GString) out = g_string_new(NULL);
    guint total = 0;
    guint shown = 0;
    guint i;

    if (limit == 0)
        limit = CLAWT_COMPUTER_LIST_DEFAULT_LIMIT;

    for (i = 0; lines[i] != NULL; i++) {
        if (*lines[i] == '\0' && lines[i + 1] == NULL)
            break;
        if (total >= offset && shown < limit) {
            g_string_append(out, lines[i]);
            g_string_append_c(out, '\n');
            shown++;
        }
        total++;
    }

    if (offset + shown < total)
        g_string_append_printf(out, "[clawtilla] %u %s; this is %u-%u. Pass "
                               "offset=%u for the next page.\n", total, noun,
                               offset + 1, offset + shown, offset + shown);
    else if (shown == 0 && total > 0)
        g_string_append_printf(out, "[clawtilla] %u %s; offset=%u is past "
                               "the end.\n", total, noun, offset);
    if (truncated)
        g_string_append_printf(out, "[clawtilla] The listing was cut at %u "
                               "KiB, so the count above is short: narrow the "
                               "search.\n",
                               (guint)(CLAWT_COMPUTER_MAX_OUTPUT_BYTES / 1024));

    return g_string_free(g_steal_pointer(&out), FALSE);
}

/* ── Read ────────────────────────────────────────────────────────── */

/* @line, cut to CLAWT_COMPUTER_READ_LINE_MAX characters on a boundary. */
static void
append_line(GString *out, guint number, const gchar *line)
{
    glong length = g_utf8_strlen(line, -1);

    g_string_append_printf(out, "%6u\t", number);
    if (length <= CLAWT_COMPUTER_READ_LINE_MAX) {
        g_string_append(out, line);
    } else {
        const gchar *cut = g_utf8_offset_to_pointer(line,
                                                    CLAWT_COMPUTER_READ_LINE_MAX);

        g_string_append_len(out, line, cut - line);
        g_string_append_printf(out, " [line cut at %d of %ld characters]",
                               CLAWT_COMPUTER_READ_LINE_MAX, length);
    }
    g_string_append_c(out, '\n');
}

gchar *
clawt_computer_file_read(ClawtComputer  *self,
                         const gchar    *path,
                         guint           offset,
                         guint           limit,
                         GCancellable   *cancellable,
                         GError        **error)
{
    g_autoptr(ClawtExecResult) result = NULL;
    g_autofree gchar *first = NULL;
    g_autofree gchar *last = NULL;
    g_auto(GStrv) lines = NULL;
    g_autoptr(GString) out = NULL;
    const gchar *args[4];
    const gchar *text;
    guint64 total;
    guint shown = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_COMPUTER(self), NULL);
    g_return_val_if_fail(path != NULL, NULL);

    if (offset == 0)
        offset = 1;
    if (limit == 0)
        limit = CLAWT_COMPUTER_READ_DEFAULT_LIMIT;

    first = g_strdup_printf("%u", offset);
    last = g_strdup_printf("%" G_GUINT64_FORMAT,
                           (guint64)offset + (guint64)limit - 1);
    args[0] = path;
    args[1] = first;
    args[2] = last;
    args[3] = NULL;

    result = run_script(self, READ_SCRIPT, args, NULL, cancellable, error);
    if (result == NULL) {
        prefix_path(error, "reading", path);
        return NULL;
    }
    if (!clawt_exec_result_succeeded(result)) {
        set_failed(error, path, result);
        return NULL;
    }

    /* The count, then the lines. */
    text = clawt_exec_result_get_stdout(result);
    lines = g_strsplit(text != NULL ? text : "", "\n", -1);
    total = g_ascii_strtoull(lines[0] != NULL ? lines[0] : "0", NULL, 10);
    out = g_string_new(NULL);

    if (total == 0)
        return g_strdup_printf("%s is empty.", path);

    for (i = 1; lines[i] != NULL && shown < limit; i++) {
        /* The split's last field is what followed the final newline. */
        if (lines[i + 1] == NULL && *lines[i] == '\0')
            break;
        append_line(out, offset + shown, lines[i]);
        shown++;
    }

    if (shown == 0)
        return g_strdup_printf("%s has %" G_GUINT64_FORMAT " lines; offset=%u "
                               "is past the end.", path, total, offset);

    if (clawt_exec_result_get_truncated(result))
        g_string_append_printf(out, "[clawtilla] The output was cut at %u KiB "
                               "after line %u: ask for fewer lines, from "
                               "offset=%u.\n",
                               (guint)(CLAWT_COMPUTER_MAX_OUTPUT_BYTES / 1024),
                               offset + shown - 1, offset + shown - 1);
    else if ((guint64)offset + shown - 1 < total)
        g_string_append_printf(out, "[clawtilla] Lines %u-%u of %"
                               G_GUINT64_FORMAT ". Pass offset=%u for more.\n",
                               offset, offset + shown - 1, total,
                               offset + shown);

    return g_string_free(g_steal_pointer(&out), FALSE);
}

/* ── Write ───────────────────────────────────────────────────────── */

gboolean
clawt_computer_file_check_writable(ClawtComputer  *self,
                                   const gchar    *path,
                                   GError        **error)
{
    g_autofree gchar *canonical = NULL;
    GPtrArray *mounts;
    guint i;

    g_return_val_if_fail(CLAWT_IS_COMPUTER(self), FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    if (!g_path_is_absolute(path))
        return TRUE;

    /* `..` collapsed first, or a/ro/../rw would match the wrong mount. */
    canonical = g_canonicalize_filename(path, "/");
    mounts = clawt_computer_get_mounts(self);

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        const gchar *target = clawt_mount_get_target(mount);

        if (clawt_mount_get_mode(mount) != CLAWT_MOUNT_MODE_RO ||
            target == NULL || !clawt_path_is_within(canonical, target))
            continue;

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "%s is inside %s, which is mounted read-only", path,
                    target);
        return FALSE;
    }

    return TRUE;
}

/* What to say about a write: the bytes and the lines. */
static gchar *
describe_written(const gchar *verb, const gchar *path, const gchar *content)
{
    gsize bytes = strlen(content);
    guint newlines = 0;
    const gchar *p;

    for (p = content; *p != '\0'; p++)
        if (*p == '\n')
            newlines++;
    if (bytes > 0 && content[bytes - 1] != '\n')
        newlines++;

    return g_strdup_printf("%s %s: %" G_GSIZE_FORMAT " bytes, %u line%s.",
                           verb, path, bytes, newlines,
                           newlines == 1 ? "" : "s");
}

/* The write itself, shared by write and edit. */
static gboolean
write_whole(ClawtComputer  *self,
            const gchar    *path,
            const gchar    *content,
            GCancellable   *cancellable,
            GError        **error)
{
    g_autoptr(ClawtExecResult) result = NULL;
    const gchar *args[2];

    args[0] = path;
    args[1] = NULL;

    result = run_script(self, WRITE_SCRIPT, args, content, cancellable, error);
    if (result == NULL) {
        prefix_path(error, "writing", path);
        return FALSE;
    }
    if (!clawt_exec_result_succeeded(result)) {
        set_failed(error, path, result);
        return FALSE;
    }

    return TRUE;
}

gchar *
clawt_computer_file_write(ClawtComputer  *self,
                          const gchar    *path,
                          const gchar    *content,
                          GCancellable   *cancellable,
                          GError        **error)
{
    g_return_val_if_fail(CLAWT_IS_COMPUTER(self), NULL);
    g_return_val_if_fail(path != NULL, NULL);
    g_return_val_if_fail(content != NULL, NULL);

    if (!g_utf8_validate(content, -1, NULL)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "the content is not UTF-8 text");
        return NULL;
    }
    if (!clawt_computer_file_check_writable(self, path, error))
        return NULL;
    if (!write_whole(self, path, content, cancellable, error))
        return NULL;

    return describe_written("Wrote", path, content);
}

/* ── Edit ────────────────────────────────────────────────────────── */

gchar *
clawt_computer_file_replace(const gchar  *text,
                            const gchar  *old_string,
                            const gchar  *new_string,
                            gboolean      replace_all,
                            guint        *count,
                            GError      **error)
{
    g_autoptr(GString) out = NULL;
    const gchar *cursor;
    const gchar *hit;
    gsize old_length;
    guint found = 0;

    g_return_val_if_fail(text != NULL, NULL);

    if (count != NULL)
        *count = 0;

    if (old_string == NULL || *old_string == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "old_string is empty; to write a whole file use "
                            "clawtilla_computer_write");
        return NULL;
    }
    if (new_string == NULL)
        new_string = "";
    if (g_strcmp0(old_string, new_string) == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "old_string and new_string are the same, so "
                            "there is nothing to change");
        return NULL;
    }

    /* Counted first, so a refusal changes nothing. */
    old_length = strlen(old_string);
    for (cursor = text; (hit = strstr(cursor, old_string)) != NULL;
         cursor = hit + old_length)
        found++;

    if (found == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "old_string was not found; read the file again "
                            "and copy the text exactly, whitespace included");
        return NULL;
    }
    if (found > 1 && !replace_all) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "old_string occurs %u times; give more of the "
                    "surrounding text so it occurs once, or set "
                    "replace_all", found);
        return NULL;
    }

    out = g_string_sized_new(strlen(text));
    for (cursor = text; (hit = strstr(cursor, old_string)) != NULL;
         cursor = hit + old_length) {
        g_string_append_len(out, cursor, hit - cursor);
        g_string_append(out, new_string);
    }
    g_string_append(out, cursor);

    if (count != NULL)
        *count = found;

    return g_string_free(g_steal_pointer(&out), FALSE);
}

gchar *
clawt_computer_file_edit(ClawtComputer  *self,
                         const gchar    *path,
                         const gchar    *old_string,
                         const gchar    *new_string,
                         gboolean        replace_all,
                         GCancellable   *cancellable,
                         GError        **error)
{
    g_autoptr(ClawtExecResult) result = NULL;
    g_autofree gchar *current = NULL;
    g_autofree gchar *changed = NULL;
    const gchar *args[2];
    const gchar *text;
    gsize length;
    gsize end;
    guint64 size = 0;
    guint count = 0;

    g_return_val_if_fail(CLAWT_IS_COMPUTER(self), NULL);
    g_return_val_if_fail(path != NULL, NULL);

    if (!clawt_computer_file_check_writable(self, path, error))
        return NULL;

    args[0] = path;
    args[1] = NULL;
    result = run_script(self, SLURP_SCRIPT, args, NULL, cancellable, error);
    if (result == NULL) {
        prefix_path(error, "reading", path);
        return NULL;
    }
    if (!clawt_exec_result_succeeded(result)) {
        set_failed(error, path, result);
        return NULL;
    }

    /*
     * Whole, or not at all: editing the first 256 KiB of a file and
     * writing that back would cut the rest off.
     */
    text = clawt_exec_result_get_stdout(result);
    length = text != NULL ? strlen(text) : 0;

    /* Back over the size, which some `wc` pad, to the `x` before it. */
    while (length > 0 && g_ascii_isspace(text[length - 1]))
        length--;
    end = length;
    while (length > 0 && g_ascii_isdigit(text[length - 1]))
        length--;
    if (end > length)
        size = g_ascii_strtoull(text + length, NULL, 10);
    while (length > 0 && g_ascii_isspace(text[length - 1]))
        length--;

    if (clawt_exec_result_get_truncated(result) || end == 0 ||
        length == 0 || text[length - 1] != 'x') {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "%s could not be read whole (it may be larger than %u "
                    "KiB); change it with clawtilla_computer_exec instead",
                    path, (guint)(CLAWT_COMPUTER_MAX_OUTPUT_BYTES / 1024));
        return NULL;
    }
    current = g_strndup(text, length - 1);

    if (size != (guint64)(length - 1)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "%s is not UTF-8 text, or it changed while it was being "
                    "read, so it was left alone; change it with "
                    "clawtilla_computer_exec instead", path);
        return NULL;
    }

    changed = clawt_computer_file_replace(current, old_string, new_string,
                                          replace_all, &count, error);
    if (changed == NULL) {
        g_prefix_error(error, "%s: ", path);
        return NULL;
    }

    if (!write_whole(self, path, changed, cancellable, error))
        return NULL;

    return g_strdup_printf("Replaced %u occurrence%s in %s.", count,
                           count == 1 ? "" : "s", path);
}

/* ── Glob ────────────────────────────────────────────────────────── */

/*
 * A glob as a GPatternSpec for find's fallback: `**` and `**` followed
 * by a separator both become `*`, which in a GPatternSpec already
 * crosses directories.  Looser than globstar, which is why bash is
 * preferred.
 */
static GPatternSpec *
fallback_pattern(const gchar *pattern)
{
    g_autoptr(GString) loose = g_string_new(NULL);
    const gchar *p;

    for (p = pattern; *p != '\0'; p++) {
        if (p[0] == '*' && p[1] == '*') {
            g_string_append_c(loose, '*');
            p++;
            if (p[1] == '/')
                p++;
            continue;
        }
        g_string_append_c(loose, *p);
    }

    return g_pattern_spec_new(loose->str);
}

gchar *
clawt_computer_file_glob(ClawtComputer  *self,
                         const gchar    *pattern,
                         const gchar    *directory,
                         guint           offset,
                         guint           limit,
                         GCancellable   *cancellable,
                         GError        **error)
{
    g_autoptr(ClawtExecResult) result = NULL;
    g_autoptr(GString) found = g_string_new(NULL);
    g_auto(GStrv) lines = NULL;
    g_autofree gchar *whole = NULL;
    const gchar *args[3];
    const gchar *text;
    gboolean by_find;
    guint i;

    g_return_val_if_fail(CLAWT_IS_COMPUTER(self), NULL);
    g_return_val_if_fail(pattern != NULL, NULL);
    g_return_val_if_fail(directory != NULL, NULL);

    if (*pattern == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "pattern is empty");
        return NULL;
    }

    whole = g_path_is_absolute(pattern)
        ? g_strdup(pattern) : g_build_filename(directory, pattern, NULL);
    args[0] = directory;
    args[1] = whole;
    args[2] = NULL;
    result = run_script(self, GLOB_SCRIPT, args, NULL, cancellable, error);
    if (result == NULL) {
        prefix_path(error, "listing", directory);
        return NULL;
    }
    if (!clawt_exec_result_succeeded(result)) {
        set_failed(error, directory, result);
        return NULL;
    }

    text = clawt_exec_result_get_stdout(result);
    lines = g_strsplit(text != NULL ? text : "", "\n", -1);
    by_find = g_strcmp0(lines[0], "find") == 0;

    /*
     * Both routes give whole paths, which the agent can hand straight to
     * the other tools.  find's are filtered here against the same whole
     * pattern, more loosely than globstar matches (fallback_pattern()).
     */
    {
        g_autoptr(GPatternSpec) spec = by_find ? fallback_pattern(whole) : NULL;
        g_autoptr(GPtrArray) kept = g_ptr_array_new();

        for (i = 1; lines[i] != NULL; i++) {
            const gchar *entry = lines[i];

            if (*entry == '\0')
                continue;
            if (by_find && !g_pattern_spec_match_string(spec, entry))
                continue;
            g_ptr_array_add(kept, (gpointer)entry);
        }
        /* find's order is the directory's; globstar's is sorted. */
        if (by_find)
            g_ptr_array_sort_values(kept, (GCompareFunc)g_strcmp0);
        for (i = 0; i < kept->len; i++) {
            g_string_append(found, g_ptr_array_index(kept, i));
            g_string_append_c(found, '\n');
        }
    }

    if (found->len == 0)
        return g_strdup_printf("Nothing under %s matches %s.", directory,
                               pattern);

    return page_lines(found->str, offset, limit,
                      clawt_exec_result_get_truncated(result), "paths");
}

/* ── Grep ────────────────────────────────────────────────────────── */

/* How many of the search's own complaints are repeated after a page. */
#define GREP_COMPLAINTS_SHOWN (5)

/* @page with what the search could not read, in the search's own words. */
static gchar *
append_unsearched(const gchar *page, const gchar *said)
{
    g_autoptr(GString) out = g_string_new(page);
    g_auto(GStrv) lines = g_strsplit(said != NULL ? said : "", "\n", -1);
    guint total = 0;
    guint i;

    g_string_append(out, "[clawtilla] Not everything could be searched, so "
                         "this may be incomplete:\n");

    for (i = 0; lines[i] != NULL; i++) {
        if (*g_strstrip(lines[i]) == '\0')
            continue;
        if (total < GREP_COMPLAINTS_SHOWN)
            g_string_append_printf(out, "  %s\n", lines[i]);
        total++;
    }

    if (total > GREP_COMPLAINTS_SHOWN)
        g_string_append_printf(out, "  and %u more\n",
                               total - GREP_COMPLAINTS_SHOWN);

    return g_string_free(g_steal_pointer(&out), FALSE);
}

gchar *
clawt_computer_file_grep(ClawtComputer  *self,
                         const gchar    *pattern,
                         const gchar    *path,
                         const gchar    *glob,
                         gboolean        ignore_case,
                         gboolean        files_only,
                         guint           context,
                         guint           offset,
                         guint           limit,
                         GCancellable   *cancellable,
                         GError        **error)
{
    g_autoptr(ClawtExecResult) result = NULL;
    g_autoptr(GPtrArray) args = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *page = NULL;
    const gchar *text;
    gint status;

    g_return_val_if_fail(CLAWT_IS_COMPUTER(self), NULL);
    g_return_val_if_fail(pattern != NULL, NULL);
    g_return_val_if_fail(path != NULL, NULL);

    if (*pattern == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "pattern is empty");
        return NULL;
    }

    /* As GREP_SCRIPT and clawt_computer_files_classify() count them. */
    g_ptr_array_add(args, g_strdup(glob != NULL ? glob : ""));
    g_ptr_array_add(args, g_strdup(pattern));
    g_ptr_array_add(args, g_strdup(path));
    if (ignore_case)
        g_ptr_array_add(args, g_strdup("-i"));
    if (files_only)
        g_ptr_array_add(args, g_strdup("-l"));
    else if (context > 0) {
        g_ptr_array_add(args, g_strdup("-C"));
        g_ptr_array_add(args, g_strdup_printf("%u", MIN(context, 50u)));
    }
    g_ptr_array_add(args, NULL);

    result = run_script(self, GREP_SCRIPT, (const gchar * const *)args->pdata,
                        NULL, cancellable, error);
    if (result == NULL) {
        prefix_path(error, "searching", path);
        return NULL;
    }

    /*
     * Both tools: 0 matched, 1 matched nothing, anything else failed --
     * except that one unreadable file under the directory is 2 as well,
     * from both, with every match found elsewhere already printed.  Those
     * matches are the answer, and what could not be read is said after
     * them, so it is not taken for the whole tree.
     */
    status = clawt_exec_result_get_exit_status(result);
    if (status == 1)
        return g_strdup_printf("No matches for %s in %s.", pattern, path);
    text = clawt_exec_result_get_stdout(result);
    if (status != 0 && (status != 2 || text == NULL || *text == '\0')) {
        set_failed(error, path, result);
        return NULL;
    }

    page = page_lines(text, offset, limit,
                      clawt_exec_result_get_truncated(result),
                      files_only ? "files" : "lines");
    if (status == 0)
        return g_steal_pointer(&page);

    return append_unsearched(page, clawt_exec_result_get_stderr(result));
}
