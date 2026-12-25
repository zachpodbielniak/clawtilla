#!/usr/bin/env bash
#
# test-gtk-markup.sh - Somebody else's words are not markup in the GTK client
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# The client passes tools/clawt-gtk-markup.sh, and the check itself is
# shown to fail: a check nobody has seen fail is one that says OK.
#
# Hermetic: reads sources, runs nothing.

set -euo pipefail

root="$(CDPATH='' cd "$(dirname "${0}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/clawt-gtk-markup-XXXXXX")"
trap 'rm -rf "${work}"' EXIT

# check <name> <pass|fail> <body>: one function, judged
check () {
    local name="${1}"
    local want="${2}"
    local got="pass"

    printf 'static void\ndraw(GtkWidget *row, JsonObject *hit)\n{\n%s\n}\n' \
        "${3}" > "${work}/${name}.c"
    bash "${root}/tools/clawt-gtk-markup.sh" "${work}/${name}.c" \
        > "${work}/${name}.log" 2>&1 || got="fail"

    if [[ "${got}" != "${want}" ]]
    then
        echo "gtk-markup test: ${name}: expected ${want}, got ${got}" >&2
        cat "${work}/${name}.log" >&2
        exit 1
    fi
}

# the recalled message that drew an empty row
check raw-title fail '    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
        clawt_json_string(hit, "body", ""));'
check raw-group fail '    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(row), clawt_json_string(hit, "description", NULL));'
check raw-banner fail '    row = adw_banner_new(clawt_json_string(hit, "problem", ""));'

# the second row in one variable, plain only on the strength of the first
check reused fail '    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
        clawt_json_string(hit, "body", ""));
    row = adw_action_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
        clawt_json_string(hit, "name", ""));'
check reused-both pass '    clawt_gtk_set_row_text(row, clawt_json_string(hit, "body", ""), NULL);
    row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
        clawt_json_string(hit, "name", ""));'
check built fail '    row = g_object_new(ADW_TYPE_ACTION_ROW, "title",
        clawt_json_string(hit, "name", ""), NULL);'
check built-second fail '    row = g_object_new(ADW_TYPE_ACTION_ROW, "title", "Name",
        "subtitle", clawt_json_string(hit, "name", ""), NULL);'
check built-plain pass '    row = g_object_new(ADW_TYPE_ACTION_ROW, "use-markup", FALSE,
        "title", clawt_json_string(hit, "name", ""), NULL);'
check built-literal pass '    row = g_object_new(ADW_TYPE_ACTION_ROW, "title", "Name", NULL);'
check tooltip fail '    gtk_widget_set_tooltip_markup(row, clawt_json_string(hit, "why", ""));'
check label fail '    gtk_label_set_markup(GTK_LABEL(row), clawt_json_string(hit, "why", ""));'
check label-escaped pass '    gtk_label_set_markup(GTK_LABEL(row), escaped);'
check label-parsed pass '    if (pango_parse_markup(markup, -1, 0, NULL, NULL, NULL, NULL))
        gtk_label_set_markup(GTK_LABEL(row), markup);'
check toast fail '    show(adw_toast_new(clawt_json_string(hit, "error", "")));'
check toast-helper pass '    show(clawt_gtk_toast_new(clawt_json_string(hit, "error", "")));'

check literal pass '    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Font");'
check made-plain pass '    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
        clawt_json_string(hit, "body", ""));'
check helper pass '    clawt_gtk_set_row_text(row, clawt_json_string(hit, "body", ""), NULL);'

cd "${root}"
bash tools/clawt-gtk-markup.sh

echo "gtk-markup test: OK"
