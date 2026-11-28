/*
 * clawt-yaml-json.h - JSON and YAML, keeping quoted text as text
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the library and its own clients: it names yaml-glib types,
 * which the public headers do not.  The functions are in clawt-config.c,
 * beside the routine getters that use them.
 */

#ifndef CLAWT_YAML_JSON_H
#define CLAWT_YAML_JSON_H

#include <glib.h>
#include <json-glib/json-glib.h>

#include "yaml-node.h"

G_BEGIN_DECLS

/**
 * clawt_config_yaml_from_json: (skip)
 * @node: a JSON value
 *
 * yaml_node_from_json_node(), except that a string YAML would read back
 * as something else -- `true`, `no`, `42`, `1.0` -- is marked
 * single-quoted, so the file says it is text and
 * clawt_config_json_from_yaml() keeps it as text.
 *
 * Returns: (transfer full): the YAML node
 */
YamlNode *clawt_config_yaml_from_json(JsonNode *node);

/**
 * clawt_config_json_from_yaml: (skip)
 * @node: a YAML node
 *
 * yaml_node_to_json_node(), except that a quoted or block scalar is a
 * string.  yaml-glib resolves every scalar from its text alone, so
 * `command: 'true'` came back as the boolean true.  A plain scalar is
 * resolved as before: `exists: true` is still a boolean.
 *
 * Returns: (transfer full): the JSON value
 */
JsonNode *clawt_config_json_from_yaml(YamlNode *node);

/**
 * clawt_config_yaml_json_refusal: (skip)
 * @node: a JSON value about to be written to the YAML config
 * @path: the name to report it under, such as `when`
 *
 * Says which string inside @node the YAML config cannot keep.  The
 * parser reads an empty string, `~` and `null` (in any case) as null
 * however they are quoted, so a string like that would not come back.
 *
 * Returns: (transfer full) (nullable): the refusal, naming the field's
 *   path, or %NULL when everything round-trips
 */
gchar *clawt_config_yaml_json_refusal(JsonNode    *node,
                                      const gchar *path);

G_END_DECLS

#endif /* CLAWT_YAML_JSON_H */
