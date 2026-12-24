/*
 * clawt-tool-arguments.c - which arguments a passed-through tool may be
 * given
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-tool-arguments-private.h"
#include "../clawt-error.h"

#include <string.h>

/* The type @name is given in @spec, or NULL when it is not in it. */
static const gchar *
argument_type(gchar **spec, const gchar *name)
{
    gsize length = strlen(name);
    guint i;

    for (i = 0; spec[i] != NULL; i++) {
        if (strncmp(spec[i], name, length) == 0 && spec[i][length] == ':')
            return spec[i] + length + 1;
    }
    return NULL;
}

/*
 * The range is part of the type: the servers narrow a JSON integer to 32
 * bits, so one that does not fit would be judged here as one number and
 * used there as another.
 */
static gboolean
argument_is(JsonNode *node, const gchar *type)
{
    GType held;
    gint64 value;

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
        return FALSE;

    held = json_node_get_value_type(node);
    if (strcmp(type, "string") == 0)
        return held == G_TYPE_STRING;
    if (strcmp(type, "bool") == 0)
        return held == G_TYPE_BOOLEAN;
    if (held != G_TYPE_INT64)
        return FALSE;

    value = json_node_get_int(node);
    return value >= (strcmp(type, "window") == 0 ? 0 : (gint64)G_MININT32) &&
           value <= (gint64)G_MAXINT32;
}

gboolean
clawt_tool_arguments_check(const ClawtToolArguments *table, const gchar *tool,
                           JsonObject *arguments, GError **error)
{
    g_auto(GStrv) spec = NULL;
    JsonObjectIter iter;
    const gchar *name;
    JsonNode *node;
    guint i;

    if (arguments == NULL || json_object_get_size(arguments) == 0)
        return TRUE;

    for (i = 0; table[i].tool != NULL; i++) {
        if (g_strcmp0(table[i].tool, tool) == 0)
            break;
    }
    spec = g_strsplit(table[i].tool != NULL ? table[i].arguments : "",
                      " ", -1);

    json_object_iter_init(&iter, arguments);
    while (json_object_iter_next(&iter, &name, &node)) {
        const gchar *type = argument_type(spec, name);

        if (type != NULL && argument_is(node, type))
            continue;

        if (type != NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                        "%s's \"%s\" is not %s; nothing was called",
                        tool, name,
                        strcmp(type, "string") == 0 ? "text"
                        : strcmp(type, "bool") == 0 ? "true or false"
                        : strcmp(type, "window") == 0
                            ? "a window id (a whole number)"
                            : "a whole number");
        } else {
            g_autofree gchar *takes = g_strjoinv(", ", spec);

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                        "%s may not be given \"%s\" here; as a tool that "
                        "only looks it takes %s. Nothing was called",
                        tool, name, takes[0] != '\0' ? takes : "no arguments");
        }
        return FALSE;
    }
    return TRUE;
}
