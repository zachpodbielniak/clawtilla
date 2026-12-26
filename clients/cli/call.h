/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#include <clawtilla.h>

/*
 * `clawtilla call`: @argv from the verb on.  @connect makes a client, or
 * says why not; @config_path is --config, for the verbs that read this
 * machine's own files, which @local answers for.
 */
gint clawt_cli_call(gint argc, gchar **argv,
                    ClawtClient *(*connect)(void),
                    gboolean (*local)(const gchar *what),
                    const gchar *config_path);
