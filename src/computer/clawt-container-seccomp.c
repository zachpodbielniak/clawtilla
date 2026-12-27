/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * clawt-container-seccomp.c - podman's filter, without the kernel's keyrings
 *
 * Made from the profile podman itself would use, at every create, rather
 * than kept as a list of ours: podman's follows the kernel, and a copy of
 * it here would refuse next year's system calls.
 */

#include "clawtilla.h"

#include "computer/clawt-container-seccomp.h"

#include <json-glib/json-glib.h>
#include <string.h>

/* What reaches a keyring. */
static const gchar *const KEY_CALLS[] = {
	"keyctl", "add_key", "request_key", NULL
};

/* @rule's `names` without the key calls.  %FALSE when none is left. */
static gboolean
drop_key_calls(JsonObject *rule)
{
	JsonNode *node = json_object_get_member(rule, "names");
	JsonArray *names;
	JsonArray *kept;
	guint i;

	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return TRUE;

	names = json_node_get_array(node);
	kept = json_array_new();
	for (i = 0; i < json_array_get_length(names); i++) {
		JsonNode *name = json_array_get_element(names, i);

		if (JSON_NODE_HOLDS_VALUE(name) &&
		    json_node_get_value_type(name) == G_TYPE_STRING &&
		    g_strv_contains(KEY_CALLS, json_node_get_string(name)))
			continue;
		json_array_add_element(kept, json_node_copy(name));
	}

	i = json_array_get_length(kept);
	json_object_set_array_member(rule, "names", kept);
	return i > 0;
}

gchar *
clawt_container_seccomp_without_keys(const gchar *profile, GError **error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonNode *root;
	JsonNode *rules_node;
	JsonNode *action;
	JsonObject *object;
	JsonArray *rules;
	guint i;

	g_return_val_if_fail(profile != NULL, NULL);

	if (!json_parser_load_from_data(parser, profile, -1, error))
		return NULL;

	root = json_parser_get_root(parser);
	object = (root != NULL && JSON_NODE_HOLDS_OBJECT(root))
		? json_node_get_object(root) : NULL;
	rules_node = (object != NULL)
		? json_object_get_member(object, "syscalls") : NULL;
	action = (object != NULL)
		? json_object_get_member(object, "defaultAction") : NULL;

	if (rules_node == NULL || !JSON_NODE_HOLDS_ARRAY(rules_node) ||
	    action == NULL || !JSON_NODE_HOLDS_VALUE(action) ||
	    json_node_get_value_type(action) != G_TYPE_STRING) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT,
		                    "it is not a seccomp profile");
		return NULL;
	}

	if (g_str_equal(json_node_get_string(action), "SCMP_ACT_ALLOW") ||
	    g_str_equal(json_node_get_string(action), "SCMP_ACT_LOG")) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT,
		                    "it allows what it does not name");
		return NULL;
	}

	rules = json_node_get_array(rules_node);
	for (i = json_array_get_length(rules); i > 0; i--) {
		JsonNode *rule = json_array_get_element(rules, i - 1);

		if (JSON_NODE_HOLDS_OBJECT(rule) &&
		    !drop_key_calls(json_node_get_object(rule)))
			json_array_remove_element(rules, i - 1);
	}

	return json_to_string(root, FALSE);
}

/* Whether @path sets seccomp_profile, comments aside. */
static gboolean
names_a_profile(const gchar *path)
{
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return FALSE;

	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (g_str_has_prefix(g_strstrip(lines[i]), "seccomp_profile"))
			return TRUE;
	}

	return FALSE;
}

gboolean
clawt_container_seccomp_is_operators(const gchar *const *config_dirs)
{
	guint i;

	g_return_val_if_fail(config_dirs != NULL, FALSE);

	for (i = 0; config_dirs[i] != NULL; i++) {
		g_autofree gchar *file = g_build_filename(config_dirs[i],
		                                          "containers.conf", NULL);
		g_autofree gchar *drop = g_strconcat(file, ".d", NULL);
		g_autoptr(GDir) dir = NULL;
		const gchar *name;

		if (names_a_profile(file))
			return TRUE;

		dir = g_dir_open(drop, 0, NULL);
		while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
			g_autofree gchar *path = g_build_filename(drop, name, NULL);

			if (g_str_has_suffix(name, ".conf") && names_a_profile(path))
				return TRUE;
		}
	}

	return FALSE;
}

gboolean
clawt_container_seccomp_write(const gchar *path, GError **error)
{
	/* Where podman looks for its own, in its order. */
	static const gchar *const ours[] = {
		"/etc/containers/seccomp.json",
		"/usr/share/containers/seccomp.json"
	};
	g_autofree gchar *user = g_build_filename(g_get_user_config_dir(),
	                                          "containers", NULL);
	const gchar *const config_dirs[] = {
		user, "/etc/containers", "/usr/share/containers", NULL
	};
	g_autofree gchar *profile = NULL;
	g_autofree gchar *filtered = NULL;
	g_autofree gchar *dir = NULL;
	guint i;

	g_return_val_if_fail(path != NULL, FALSE);

	if (clawt_container_seccomp_is_operators(config_dirs)) {
		g_info("containers keep the seccomp profile containers.conf names");
		return FALSE;
	}

	for (i = 0; profile == NULL && i < G_N_ELEMENTS(ours); i++) {
		g_autoptr(GError) unread = NULL;

		if (!g_file_get_contents(ours[i], &profile, NULL, &unread))
			continue;

		filtered = clawt_container_seccomp_without_keys(profile, &unread);
		if (filtered == NULL) {
			g_message("containers are made with podman's own seccomp "
			          "filter, which lets them ask for the kernel's keys: "
			          "%s: %s", ours[i], unread->message);
			return FALSE;
		}
	}

	if (filtered == NULL) {
		g_message("containers are made with podman's own seccomp filter, "
		          "which lets them ask for the kernel's keys: there is no "
		          "%s to make one from", ours[G_N_ELEMENTS(ours) - 1]);
		return FALSE;
	}

	dir = g_path_get_dirname(path);
	return clawt_ensure_dir(dir, 0700, error) &&
	       g_file_set_contents_full(path, filtered, -1,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0600,
	                                error);
}
