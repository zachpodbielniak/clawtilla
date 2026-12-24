/*
 * clawt-tool-arguments-private.h - which arguments a passed-through tool
 * may be given
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef CLAWT_TOOL_ARGUMENTS_PRIVATE_H
#define CLAWT_TOOL_ARGUMENTS_PRIVATE_H

#include <glib.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/*
 * One tool's arguments: `name:type` words separated by spaces, where the
 * type is string, bool, int (32 bits, what the servers read it into) or
 * window (an int that is a window id, so never negative).
 */
typedef struct {
    const gchar *tool;
    const gchar *arguments;
} ClawtToolArguments;

/*
 * Whether every member of @arguments is named for @tool in @table and is
 * of its type.  @table ends in a %NULL tool; a tool with no row takes no
 * arguments at all.
 */
gboolean clawt_tool_arguments_check(const ClawtToolArguments *table,
                                    const gchar              *tool,
                                    JsonObject               *arguments,
                                    GError                  **error);

G_END_DECLS

#endif /* CLAWT_TOOL_ARGUMENTS_PRIVATE_H */
