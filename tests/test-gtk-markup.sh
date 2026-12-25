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

check literal pass '    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Font");'
check made-plain pass '    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
        clawt_json_string(hit, "body", ""));'
check helper pass '    clawt_gtk_set_row_text(row, clawt_json_string(hit, "body", ""), NULL);'

cd "${root}"
bash tools/clawt-gtk-markup.sh

echo "gtk-markup test: OK"
