/*
 * clawt-point-settings.c - Point and Chat's settings, on this machine
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.  See clawt-point-settings.h.
 */

#include "clawtilla.h"
#include "point/clawt-point-settings.h"

#include <yaml-glib.h>
#include <string.h>

/* The backend choices, in the order a preferences row offers them. */
static const gchar *const backend_choices[] = {
    "auto", "gowl", "portal", "pick", NULL
};

/*
 * The deny list's default: password managers, password and
 * authentication prompts, the lock screen, and any window calling
 * itself a password -- the same as cmacs-gowl-edit-field-deny, so the
 * two Point and Chats refuse the same windows.
 */
#define DEFAULT_DENY \
    "keepass,bitwarden,1password,lastpass,enpass,proton[-. ]?pass," \
    "seahorse,org\\.gnome\\.World\\.Secrets,pinentry,polkit," \
    "gcr-prompter,gowl-lock,swaylock,screen ?lock,password"

/* The one table.  Its order is the file's order and the page's. */
static const ClawtPointSettingInfo point_settings[] = {
    { "send_image", CLAWT_POINT_SETTING_BOOLEAN, "Send the picture",
      "Send the cropped picture of what was pointed at with the message. "
      "Off sends the text context only: the window, the selection, and "
      "what was read from the screen.",
      "true", 0, 0, NULL },
    { "work_preamble", CLAWT_POINT_SETTING_STRING, "Work item instruction",
      "What Ctrl+Enter puts in front of the message so the agent logs the "
      "work and does not start it. Empty is the built-in instruction.",
      "", 0, 0, NULL },
    { "deny_apps", CLAWT_POINT_SETTING_STRINGS, "Never capture",
      "Windows Point and Chat never reads: regular expressions matched, "
      "ignoring case, against the app id and the window title. Checked "
      "before anything is captured.",
      DEFAULT_DENY, 0, 0, NULL },
    { "crop_width", CLAWT_POINT_SETTING_INTEGER, "Crop width",
      "How wide a picture is taken around the pointer, in screen pixels. "
      "The crop is moved to lie inside the window, never into its "
      "neighbour.",
      "900", CLAWT_POINT_CROP_MIN, CLAWT_POINT_CROP_MAX, NULL },
    { "crop_height", CLAWT_POINT_SETTING_INTEGER, "Crop height",
      "How tall a picture is taken around the pointer, in screen pixels.",
      "420", CLAWT_POINT_CROP_MIN, CLAWT_POINT_CROP_MAX, NULL },
    { "backend", CLAWT_POINT_SETTING_CHOICE, "Capture with",
      "auto uses gowl when it answers and the desktop portals otherwise; "
      "gowl, portal or pick forces one (pick asks you to select a region "
      "every time).",
      "auto", 0, 0, backend_choices },

    /*
     * Remote view's (docs/remote-view.org).  Here, beside the deny list
     * they share, because they are this machine's: which of its own
     * servers it offers, and for how long the eye stays on by default.
     */
    { "view_endpoints", CLAWT_POINT_SETTING_STRINGS, "Remote view offers",
      "What turning remote view on offers the agent: screen (pictures, "
      "windows and text, always only looking), gowl (gowl's own tools, "
      "when gowl is running) and cmacs (cmacs's tools, when cmacs is "
      "running). Tools that act are refused unless Drive is on.",
      "screen,gowl,cmacs", 0, 0, NULL },
    { "view_minutes", CLAWT_POINT_SETTING_INTEGER, "Remote view lasts",
      "How many minutes remote view stays on once turned on, unless you "
      "turn it off first. The fleet caps it (remote_view.max_lease_minutes).",
      "30", 1, 1440, NULL },
    { "view_cmacs_socket", CLAWT_POINT_SETTING_STRING, "cmacs MCP socket",
      "The cmacs MCP socket remote view offers. Empty finds the newest "
      "running cmacs's ($XDG_RUNTIME_DIR/cmacs-mcp-PID.sock).",
      "", 0, 0, NULL },
};

struct _ClawtPointSettings {
    gboolean           send_image;
    gchar             *work_preamble;     /* NULL: the default */
    gchar            **deny_apps;
    gint               crop_width;
    gint               crop_height;
    ClawtPointBackend  backend;           /* NONE: auto */
    gchar            **view_endpoints;
    gint               view_minutes;
    gchar             *view_cmacs_socket; /* NULL: find it */
    GPtrArray         *problems;

    /*
     * One capture's request, never read from or written to point.yaml:
     * a settings object is copied for every capture, which makes the
     * copy the natural place to say what this one capture is of.
     */
    ClawtPointScope    scope;
    gchar             *window_id;
    gchar             *monitor;
    gboolean           identify_only;
};

G_DEFINE_BOXED_TYPE(ClawtPointSettings, clawt_point_settings,
                    clawt_point_settings_copy, clawt_point_settings_free)

guint
clawt_point_setting_count(void)
{
    return G_N_ELEMENTS(point_settings);
}

const ClawtPointSettingInfo *
clawt_point_setting_nth(guint index)
{
    return index < G_N_ELEMENTS(point_settings) ? &point_settings[index]
                                                : NULL;
}

const ClawtPointSettingInfo *
clawt_point_setting_lookup(const gchar *key)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS(point_settings); i++)
        if (g_strcmp0(point_settings[i].key, key) == 0)
            return &point_settings[i];
    return NULL;
}

/* A comma-separated list, each item trimmed, empties dropped. */
static gchar **
split_list(const gchar *text)
{
    g_auto(GStrv) parts = g_strsplit(text != NULL ? text : "", ",", -1);
    GPtrArray *out = g_ptr_array_new();
    guint i;

    for (i = 0; parts[i] != NULL; i++) {
        g_strstrip(parts[i]);
        if (*parts[i] != '\0')
            g_ptr_array_add(out, g_strdup(parts[i]));
    }
    g_ptr_array_add(out, NULL);
    return (gchar **)g_ptr_array_free(out, FALSE);
}

ClawtPointSettings *
clawt_point_settings_new(void)
{
    ClawtPointSettings *self = g_new0(ClawtPointSettings, 1);
    guint i;

    self->problems = g_ptr_array_new_with_free_func(g_free);
    /* Every default from the table, through the same setter a file
       goes through: two spellings of a default drift (AGENTS.md). */
    for (i = 0; i < G_N_ELEMENTS(point_settings); i++) {
        gboolean ok = clawt_point_settings_set_text(
            self, point_settings[i].key, point_settings[i].default_text,
            NULL);

        g_assert(ok);
    }
    return self;
}

ClawtPointSettings *
clawt_point_settings_copy(ClawtPointSettings *self)
{
    ClawtPointSettings *copy;
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    copy = g_new0(ClawtPointSettings, 1);
    copy->send_image = self->send_image;
    copy->work_preamble = g_strdup(self->work_preamble);
    copy->deny_apps = g_strdupv(self->deny_apps);
    copy->crop_width = self->crop_width;
    copy->crop_height = self->crop_height;
    copy->backend = self->backend;
    copy->view_endpoints = g_strdupv(self->view_endpoints);
    copy->view_minutes = self->view_minutes;
    copy->view_cmacs_socket = g_strdup(self->view_cmacs_socket);
    copy->scope = self->scope;
    copy->window_id = g_strdup(self->window_id);
    copy->monitor = g_strdup(self->monitor);
    copy->identify_only = self->identify_only;
    copy->problems = g_ptr_array_new_with_free_func(g_free);
    for (i = 0; i < self->problems->len; i++)
        g_ptr_array_add(copy->problems,
                        g_strdup(g_ptr_array_index(self->problems, i)));
    return copy;
}

void
clawt_point_settings_free(ClawtPointSettings *self)
{
    if (self == NULL)
        return;
    g_free(self->work_preamble);
    g_strfreev(self->deny_apps);
    g_strfreev(self->view_endpoints);
    g_free(self->view_cmacs_socket);
    g_free(self->window_id);
    g_free(self->monitor);
    g_ptr_array_unref(self->problems);
    g_free(self);
}

gchar *
clawt_point_settings_default_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "clawtilla",
                            "point.yaml", NULL);
}

GPtrArray *
clawt_point_settings_get_problems(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->problems;
}

/* ── Text in and out, dispatched on the table's type ─────────────────── */

gchar *
clawt_point_settings_get_text(ClawtPointSettings *self, const gchar *key)
{
    const ClawtPointSettingInfo *info = clawt_point_setting_lookup(key);

    g_return_val_if_fail(self != NULL, NULL);

    if (info == NULL)
        return NULL;
    if (g_strcmp0(key, "send_image") == 0)
        return g_strdup(self->send_image ? "true" : "false");
    if (g_strcmp0(key, "work_preamble") == 0)
        return g_strdup(self->work_preamble != NULL ? self->work_preamble
                                                    : "");
    if (g_strcmp0(key, "deny_apps") == 0)
        return g_strjoinv(",", self->deny_apps);
    if (g_strcmp0(key, "crop_width") == 0)
        return g_strdup_printf("%d", self->crop_width);
    if (g_strcmp0(key, "crop_height") == 0)
        return g_strdup_printf("%d", self->crop_height);
    if (g_strcmp0(key, "backend") == 0)
        return g_strdup(backend_choices[self->backend]);
    if (g_strcmp0(key, "view_endpoints") == 0)
        return g_strjoinv(",", self->view_endpoints);
    if (g_strcmp0(key, "view_minutes") == 0)
        return g_strdup_printf("%d", self->view_minutes);
    if (g_strcmp0(key, "view_cmacs_socket") == 0)
        return g_strdup(self->view_cmacs_socket != NULL
                            ? self->view_cmacs_socket : "");
    /* A key in the table with no field here is this file's bug. */
    g_return_val_if_reached(NULL);
}

gboolean
clawt_point_settings_set_text(ClawtPointSettings  *self,
                              const gchar         *key,
                              const gchar         *text,
                              GError             **error)
{
    const ClawtPointSettingInfo *info = clawt_point_setting_lookup(key);
    g_autofree gchar *value = NULL;

    g_return_val_if_fail(self != NULL, FALSE);

    if (info == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "point.yaml has no setting '%s'",
                    key != NULL ? key : "");
        return FALSE;
    }
    value = g_strstrip(g_strdup(text != NULL ? text : ""));

    /*
     * Every type is named and checked first; the field is written only
     * once the value is known to be good, so a refusal changes nothing.
     */
    switch (info->type) {
    case CLAWT_POINT_SETTING_BOOLEAN: {
        gboolean on;

        if (g_ascii_strcasecmp(value, "true") == 0)
            on = TRUE;
        else if (g_ascii_strcasecmp(value, "false") == 0)
            on = FALSE;
        else {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "%s must be true or false, not '%s'", key, value);
            return FALSE;
        }
        self->send_image = on;
        return TRUE;
    }
    /*
     * Each string key names its own field; a type shared by two keys
     * must not decide which one is written.
     */
    case CLAWT_POINT_SETTING_STRING:
        if (g_strcmp0(key, "view_cmacs_socket") == 0) {
            g_free(self->view_cmacs_socket);
            self->view_cmacs_socket = *value != '\0' ? g_steal_pointer(&value)
                                                     : NULL;
            return TRUE;
        }
        g_free(self->work_preamble);
        self->work_preamble = *value != '\0' ? g_steal_pointer(&value) : NULL;
        return TRUE;
    case CLAWT_POINT_SETTING_STRINGS:
        if (g_strcmp0(key, "view_endpoints") == 0) {
            g_auto(GStrv) names = split_list(value);
            guint i;

            /* A name remote view has no endpoint for is refused here,
               not offered and refused by the daemon later. */
            for (i = 0; names[i] != NULL; i++) {
                if (!clawt_view_endpoint_is_known(names[i])) {
                    g_set_error(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "%s: '%s' is not screen, gowl or cmacs",
                                key, names[i]);
                    return FALSE;
                }
            }
            g_strfreev(self->view_endpoints);
            self->view_endpoints = g_steal_pointer(&names);
            return TRUE;
        }
        g_strfreev(self->deny_apps);
        self->deny_apps = split_list(value);
        return TRUE;
    case CLAWT_POINT_SETTING_INTEGER: {
        gint64 n = 0;

        if (!g_ascii_string_to_signed(value, 10, info->minimum,
                                      info->maximum, &n, NULL)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "%s must be a whole number from %d to %d, not '%s'",
                        key, info->minimum, info->maximum, value);
            return FALSE;
        }
        if (g_strcmp0(key, "crop_width") == 0)
            self->crop_width = (gint)n;
        else if (g_strcmp0(key, "view_minutes") == 0)
            self->view_minutes = (gint)n;
        else
            self->crop_height = (gint)n;
        return TRUE;
    }
    case CLAWT_POINT_SETTING_CHOICE: {
        guint i;

        for (i = 0; info->choices[i] != NULL; i++)
            if (g_ascii_strcasecmp(value, info->choices[i]) == 0) {
                /* backend_choices is in ClawtPointBackend's order, with
                   auto where NONE is */
                self->backend = (ClawtPointBackend)i;
                return TRUE;
            }
        {
            g_autofree gchar *known = g_strjoinv(", ",
                                                 (gchar **)info->choices);

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "%s must be one of %s, not '%s'", key, known, value);
        }
        return FALSE;
    }
    }
    g_return_val_if_reached(FALSE);
}

gboolean
clawt_point_settings_get_send_image(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, TRUE);

    return self->send_image;
}

const gchar *
clawt_point_settings_get_work_preamble(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->work_preamble;
}

const gchar * const *
clawt_point_settings_get_deny_apps(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return (const gchar * const *)self->deny_apps;
}

void
clawt_point_settings_get_crop(ClawtPointSettings *self,
                              gint               *out_width,
                              gint               *out_height)
{
    g_return_if_fail(self != NULL);

    if (out_width != NULL)
        *out_width = self->crop_width;
    if (out_height != NULL)
        *out_height = self->crop_height;
}

ClawtPointBackend
clawt_point_settings_get_backend(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_POINT_BACKEND_NONE);

    return self->backend;
}

/* ── The privacy gate ────────────────────────────────────────────────── */

static gboolean
pattern_matches(const gchar *pattern, const gchar *subject)
{
    g_autoptr(GRegex) regex = NULL;
    g_autofree gchar *folded_pattern = NULL;
    g_autofree gchar *folded_subject = NULL;

    if (subject == NULL || *subject == '\0')
        return FALSE;
    regex = g_regex_new(pattern, G_REGEX_CASELESS, 0, NULL);
    if (regex != NULL)
        return g_regex_match(regex, subject, 0, NULL);

    /* A pattern that is not a regular expression still denies what it
       names, as text: failing open on a typo would capture the window
       the person meant to protect. */
    folded_pattern = g_utf8_casefold(pattern, -1);
    folded_subject = g_utf8_casefold(subject, -1);
    return strstr(folded_subject, folded_pattern) != NULL;
}

gchar *
clawt_point_settings_denies(ClawtPointSettings *self,
                            const gchar        *app_id,
                            const gchar        *title)
{
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    for (i = 0; self->deny_apps[i] != NULL; i++)
        if (pattern_matches(self->deny_apps[i], app_id) ||
            pattern_matches(self->deny_apps[i], title))
            return g_strdup(self->deny_apps[i]);
    return NULL;
}

/* ── The file ────────────────────────────────────────────────────────── */

/* A YAML scalar's text, or the items of a sequence joined with commas;
   NULL for anything else (a mapping). */
static gchar *
node_text(YamlNode *node, gboolean *is_list)
{
    *is_list = FALSE;
    if (node == NULL)
        return NULL;
    switch (yaml_node_get_node_type(node)) {
    case YAML_NODE_SCALAR:
        return g_strdup(yaml_node_get_scalar(node) != NULL
                        ? yaml_node_get_scalar(node) : "");
    case YAML_NODE_SEQUENCE: {
        YamlSequence *seq = yaml_node_get_sequence(node);
        GString *out = g_string_new(NULL);
        guint i;

        *is_list = TRUE;
        for (i = 0; i < yaml_sequence_get_length(seq); i++) {
            YamlNode *item = yaml_sequence_get_element(seq, i);
            const gchar *s;

            if (item == NULL ||
                yaml_node_get_node_type(item) != YAML_NODE_SCALAR) {
                g_string_free(out, TRUE);
                return NULL;
            }
            s = yaml_node_get_scalar(item);
            /* A comma inside one pattern would split it in two. */
            if (s != NULL && strchr(s, ',') != NULL) {
                g_string_free(out, TRUE);
                return NULL;
            }
            if (out->len > 0)
                g_string_append_c(out, ',');
            g_string_append(out, s != NULL ? s : "");
        }
        return g_string_free(out, FALSE);
    }
    case YAML_NODE_MAPPING:
    default:
        return NULL;
    }
}

ClawtPointSettings *
clawt_point_settings_parse(const gchar *text, GError **error)
{
    g_autoptr(YamlParser) parser = NULL;
    g_autoptr(ClawtPointSettings) self = clawt_point_settings_new();
    YamlNode *root;
    YamlMapping *mapping;
    guint i;

    g_return_val_if_fail(text != NULL, NULL);

    if (*text == '\0')
        return g_steal_pointer(&self);

    parser = yaml_parser_new();
    if (!yaml_parser_load_from_data(parser, text, -1, error))
        return NULL;
    root = yaml_parser_get_root(parser);
    if (root == NULL)
        return g_steal_pointer(&self);
    if (yaml_node_get_node_type(root) != YAML_NODE_MAPPING) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "point.yaml must be a mapping of settings");
        return NULL;
    }

    mapping = yaml_node_get_mapping(root);
    for (i = 0; i < yaml_mapping_get_size(mapping); i++) {
        const gchar *key = yaml_mapping_get_key(mapping, i);
        const ClawtPointSettingInfo *info = clawt_point_setting_lookup(key);
        gboolean is_list = FALSE;
        g_autofree gchar *value = NULL;
        g_autoptr(GError) bad = NULL;

        if (info == NULL) {
            g_ptr_array_add(self->problems, g_strdup_printf(
                "'%s' is not a Point and Chat setting; it was ignored",
                key != NULL ? key : ""));
            continue;
        }
        value = node_text(yaml_mapping_get_member(mapping, key), &is_list);
        if (value == NULL ||
            (is_list && info->type != CLAWT_POINT_SETTING_STRINGS)) {
            g_ptr_array_add(self->problems, g_strdup_printf(
                "%s is not the kind of value it takes (%s); its default "
                "is used", key,
                info->type == CLAWT_POINT_SETTING_STRINGS
                    ? "a list of patterns without commas" : "one value"));
            continue;
        }
        if (!clawt_point_settings_set_text(self, key, value, &bad))
            g_ptr_array_add(self->problems, g_strdup_printf(
                "%s; its default is used", bad->message));
    }
    return g_steal_pointer(&self);
}

ClawtPointSettings *
clawt_point_settings_load(const gchar *path, GError **error)
{
    g_autofree gchar *resolved = NULL;
    g_autofree gchar *text = NULL;
    ClawtPointSettings *self;

    resolved = path != NULL ? clawt_expand_path(path)
                            : clawt_point_settings_default_path();
    if (!g_file_test(resolved, G_FILE_TEST_EXISTS))
        return clawt_point_settings_new();
    if (!g_file_get_contents(resolved, &text, NULL, error)) {
        g_prefix_error(error, "%s: ", resolved);
        return NULL;
    }
    self = clawt_point_settings_parse(text, error);
    if (self == NULL)
        g_prefix_error(error, "%s: ", resolved);
    return self;
}

/* A YAML double-quoted scalar. */
static void
append_yaml_string(GString *out, const gchar *s)
{
    g_string_append_c(out, '"');
    for (; *s != '\0'; s++) {
        switch (*s) {
        case '"':  g_string_append(out, "\\\""); break;
        case '\\': g_string_append(out, "\\\\"); break;
        case '\n': g_string_append(out, "\\n"); break;
        case '\t': g_string_append(out, "\\t"); break;
        case '\r': g_string_append(out, "\\r"); break;
        default:
            if ((guchar)*s < 0x20)
                g_string_append_printf(out, "\\x%02x", (guchar)*s);
            else
                g_string_append_c(out, *s);
        }
    }
    g_string_append_c(out, '"');
}

/* A paragraph as `# ` comment lines of at most about 72 columns. */
static void
append_comment(GString *out, const gchar *doc)
{
    g_auto(GStrv) words = g_strsplit(doc, " ", -1);
    gsize column = 0;
    guint i;

    for (i = 0; words[i] != NULL; i++) {
        if (column == 0) {
            g_string_append(out, "#");
            column = 1;
        }
        if (column > 1 && column + 1 + strlen(words[i]) > 72) {
            g_string_append(out, "\n#");
            column = 1;
        }
        g_string_append_c(out, ' ');
        g_string_append(out, words[i]);
        column += 1 + strlen(words[i]);
    }
    if (column > 0)
        g_string_append_c(out, '\n');
}

gchar *
clawt_point_settings_to_data(ClawtPointSettings *self)
{
    GString *out;
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    out = g_string_new(
        "# clawtilla Point and Chat (docs/point.org)\n"
        "#\n"
        "# What Point and Chat may capture and send from this machine.\n"
        "# Written by the Point and Chat page of the clients' settings;\n"
        "# edit it by hand if you prefer. Not part of clawtilla.yaml: it\n"
        "# is about this screen, not the fleet.\n");

    for (i = 0; i < G_N_ELEMENTS(point_settings); i++) {
        const ClawtPointSettingInfo *info = &point_settings[i];
        g_autofree gchar *text = clawt_point_settings_get_text(self,
                                                               info->key);

        g_string_append_c(out, '\n');
        append_comment(out, info->doc);
        g_string_append_printf(out, "%s:", info->key);
        switch (info->type) {
        case CLAWT_POINT_SETTING_STRINGS: {
            /*
             * The key's own list.  Writing deny_apps for every list-typed
             * key put the deny list under view_endpoints too, which the
             * next load refused as not being endpoint names.
             */
            gchar **list = g_strcmp0(info->key, "view_endpoints") == 0
                               ? self->view_endpoints : self->deny_apps;
            guint j;

            if (list == NULL || list[0] == NULL)
                g_string_append(out, " []\n");
            else {
                g_string_append_c(out, '\n');
                for (j = 0; list[j] != NULL; j++) {
                    g_string_append(out, "  - ");
                    append_yaml_string(out, list[j]);
                    g_string_append_c(out, '\n');
                }
            }
            break;
        }
        case CLAWT_POINT_SETTING_STRING:
            g_string_append_c(out, ' ');
            append_yaml_string(out, text);
            g_string_append_c(out, '\n');
            break;
        case CLAWT_POINT_SETTING_BOOLEAN:
        case CLAWT_POINT_SETTING_INTEGER:
        case CLAWT_POINT_SETTING_CHOICE:
            g_string_append_printf(out, " %s\n", text);
            break;
        }
    }
    return g_string_free(out, FALSE);
}

gboolean
clawt_point_settings_save(ClawtPointSettings  *self,
                          const gchar         *path,
                          GError             **error)
{
    g_autofree gchar *resolved = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *text = NULL;

    g_return_val_if_fail(self != NULL, FALSE);

    resolved = path != NULL ? clawt_expand_path(path)
                            : clawt_point_settings_default_path();
    dir = g_path_get_dirname(resolved);
    if (!clawt_ensure_dir(dir, 0700, error))
        return FALSE;
    text = clawt_point_settings_to_data(self);
    return clawt_write_file_atomic(resolved, text, -1, 0600, FALSE, error);
}

typedef struct {
    gchar *path;
    gchar *key;
    gchar *text;
} KeyWrite;

static void
key_write_free(gpointer data)
{
    KeyWrite *write = data;

    g_free(write->path);
    g_free(write->key);
    g_free(write->text);
    g_free(write);
}

static void
key_write_run(gpointer data, gpointer user_data)
{
    g_autoptr(GTask) task = data;
    KeyWrite *write = g_task_get_task_data(task);
    ClawtPointSettings *settings;
    GError *error = NULL;

    (void)user_data;

    if (g_task_return_error_if_cancelled(task))
        return;

    settings = clawt_point_settings_load(write->path, &error);

    if (settings != NULL &&
        clawt_point_settings_set_text(settings, write->key, write->text,
                                      &error))
        clawt_point_settings_save(settings, write->path, &error);

    g_clear_pointer(&settings, clawt_point_settings_free);

    if (error != NULL)
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);
}

void
clawt_point_settings_set_key_async(const gchar         *path,
                                   const gchar         *key,
                                   const gchar         *text,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data)
{
    static gsize pool = 0;
    KeyWrite *write;
    GTask *task;

    g_return_if_fail(key != NULL);
    g_return_if_fail(text != NULL);

    /*
     * A pool of one: g_task_run_in_thread() starts them side by side, and
     * a switch pressed twice could be left as the first press said.
     */
    if (g_once_init_enter(&pool))
        g_once_init_leave(&pool, (gsize)g_thread_pool_new(
            key_write_run, NULL, 1, FALSE, NULL));

    write = g_new0(KeyWrite, 1);
    write->path = g_strdup(path);
    write->key = g_strdup(key);
    write->text = g_strdup(text);

    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_point_settings_set_key_async);
    g_task_set_task_data(task, write, key_write_free);
    g_thread_pool_push((GThreadPool *)pool, task, NULL);
}

gboolean
clawt_point_settings_set_key_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── Remote view, and one capture's request ──────────────────────── */

const gchar *const *
clawt_point_settings_get_view_endpoints(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return (const gchar *const *)self->view_endpoints;
}

gint
clawt_point_settings_get_view_minutes(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, 30);
    return self->view_minutes;
}

const gchar *
clawt_point_settings_get_view_cmacs_socket(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->view_cmacs_socket;
}

void
clawt_point_settings_set_scope(ClawtPointSettings *self,
                               ClawtPointScope     scope,
                               const gchar        *window_id,
                               const gchar        *monitor)
{
    g_return_if_fail(self != NULL);

    self->scope = scope;
    g_free(self->window_id);
    self->window_id = g_strdup(window_id);
    g_free(self->monitor);
    self->monitor = g_strdup(monitor);
}

ClawtPointScope
clawt_point_settings_get_scope(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_POINT_SCOPE_POINTER);
    return self->scope;
}

const gchar *
clawt_point_settings_get_window_id(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->window_id;
}

const gchar *
clawt_point_settings_get_monitor(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->monitor;
}

void
clawt_point_settings_set_identify_only(ClawtPointSettings *self,
                                       gboolean            identify_only)
{
    g_return_if_fail(self != NULL);
    self->identify_only = identify_only;
}

gboolean
clawt_point_settings_get_identify_only(ClawtPointSettings *self)
{
    g_return_val_if_fail(self != NULL, FALSE);
    return self->identify_only;
}
