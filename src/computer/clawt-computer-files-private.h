/*
 * clawt-computer-files-private.h - What the words of a file tool's command are
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private: not in <clawtilla.h>, not scanned into the GIR.  The sandbox's
 * scan reads every word of an agent's command as something it might run
 * or open, which is right for a command an agent wrote.  The file tools'
 * scripts are clawtilla's own and take their arguments as data, so a
 * search for the word `sudo` was refused as an attempt to run it.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef enum {
    CLAWT_FILE_WORD_COMMAND = 0,  /* checked in every way there is */
    CLAWT_FILE_WORD_PATH,         /* opened, never run */
    CLAWT_FILE_WORD_TEXT          /* neither: a pattern to look for */
} ClawtFileWord;

/*
 * clawt_computer_files_classify:
 * @argv: (array zero-terminated=1): a command
 * @index: which of its words, inside @argv
 *
 * Recognises a command by the whole text of its script, so an agent that
 * runs one of these scripts itself gets what the script does and nothing
 * else.
 *
 * Returns: what that word is; %CLAWT_FILE_WORD_COMMAND for every word of
 *   a command that is not one of the file tools'
 *
 * Since: 0.102.0
 */
ClawtFileWord clawt_computer_files_classify(const gchar * const *argv,
                                            gsize                index);

G_END_DECLS
