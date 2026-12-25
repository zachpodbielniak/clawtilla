#!/usr/bin/env bash
#
# clawt-gtk-markup.sh - Text from elsewhere, handed to a markup parser
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# A libadwaita row, group, banner and status page all read their text as
# Pango markup unless told otherwise.  A message, a memory or a skill's
# description holding a bare "<" or "&" then draws an empty row, and one
# holding real markup is drawn as styled text with live links.  Nothing in
# a build says so: the page renders, with a line missing (VENTURE #1034).
#
# So a text that is not written in the source has to reach these widgets
# one of the plain ways:
#
#   rows     clawt_gtk_set_row_text(), clawt_gtk_combo_row_new(), or
#            use-markup FALSE on that row, in the function that sets it
#   groups   clawt_gtk_group_set_title(), clawt_gtk_group_set_description()
#   banners  clawt_gtk_banner_new()
#   pages    g_markup_escape_text() into a variable called `escaped`
#
# A sentence the library wrote -- clawt_*_label(), _explanation(),
# _title(), _notice(), _summary(ENUM) -- counts as written in the source.
# What it cannot follow is a row handed from one function to another
# under another name: it reports it, and a comment saying "plain-row: NAME"
# where the text is set answers it.
#
# Usage: clawt-gtk-markup.sh [file...]   (default: clients/gtk/*.c)

set -euo pipefail

files=("$@")

if [[ ${#files[@]} -eq 0 ]]
then
    files=(clients/gtk/*.c)
fi

if [[ ! -e "${files[0]}" ]]
then
    echo "gtk-markup: no sources to check" >&2
    exit 1
fi

if awk '
    # The arguments of the call whose "(" is at the start of @text, joined
    # on one line.
    function arguments(text,    i, c, depth, quoted, out) {
        depth = 0; quoted = 0; out = ""
        for (i = 1; i <= length(text); i++) {
            c = substr(text, i, 1)
            if (quoted) {
                if (c == "\\") { out = out c substr(text, ++i, 1); continue }
                if (c == "\"") quoted = 0
            } else if (c == "\"") {
                quoted = 1
            } else if (c == "(") {
                if (depth++ == 0) continue
            } else if (c == ")") {
                if (--depth == 0) return out
            }
            out = out ((c == "\n" || c == "\t") ? " " : c)
        }
        return out
    }

    # Where the first argument ends.
    function first_comma(args,    i, c, depth) {
        depth = 0
        for (i = 1; i <= length(args); i++) {
            c = substr(args, i, 1)
            if (c == "(") depth++
            else if (c == ")") depth--
            else if (c == "," && depth == 0) return i
        }
        return length(args)
    }

    # Whether @value can only be text written in this tree.
    function ours(value,    bare) {
        bare = value
        gsub(/\\"/, "", bare)
        gsub(/"[^"]*"/, "", bare)
        gsub(/[ ]+/, " ", bare)
        if (bare ~ /^ *$/) return 1
        # a macro of ours, or NULL
        if (bare ~ /^ *[A-Z][A-Z0-9_]+ *$/) return 1
        if (bare ~ /^[^?]*\?[ ()]*:[ ()]*$/) return 1
        return bare ~ /^ *clawt_[a-z_]*(label|explanation|title|notice|summary)\([^"]*\) *$/ &&
               bare !~ /_type_label\(/
    }

    # A row kept in a struct is made in one function and filled in another,
    # so the whole file is asked whether it was made plain.
    function made_plain(widget,    line) {
        if (loaded != FILENAME) {
            whole = ""
            while ((getline line < FILENAME) > 0) whole = whole line
            close(FILENAME)
            gsub(/[ \t]/, "", whole)
            loaded = FILENAME
        }
        return index(whole, "use_markup(ADW_PREFERENCES_ROW(" widget "),FALSE") > 0 ||
               index(whole, "plain-row:" widget) > 0 ||
               index(whole, widget "=clawt_gtk_combo_row_new(") > 0
    }

    function check(body, call, kind,    rest, at, args, comma, widget, value, plain) {
        rest = body
        while ((at = match(rest, call "[ ]*\\(")) > 0) {
            args = arguments(substr(rest, at + RLENGTH - 1))
            comma = first_comma(args)
            widget = substr(args, 1, comma - 1)
            value = substr(args, comma + 1)
            sub(/^[^(]*\(/, "", widget); sub(/\) *$/, "", widget)
            gsub(/ /, "", widget)
            plain = ours(value)
            if (!plain && kind == "row")
                plain = index(body, "ADW_IS_PREFERENCES_ROW(" widget ")") > 0 ||
                        index(flat, "use_markup(ADW_PREFERENCES_ROW(" widget "),FALSE") > 0 ||
                        index(flat, widget "=clawt_gtk_combo_row_new(") > 0 ||
                        index(flat, "clawt_gtk_set_row_text(" widget ",") > 0 ||
                        index(body, "plain-row: " widget) > 0 ||
                        index(widget, "->") > 0 && made_plain(widget)
            if (!plain && kind != "row")
                plain = value ~ /^ *escaped *$/
            if (!plain) {
                printf "%s: %s(%s): %s\n", FILENAME, call, widget, value
                bad++
            }
            rest = substr(rest, at + RLENGTH)
        }
    }

    # The three helpers everybody else goes through are clawt-window.c`s.
    function finish(    ) {
        flat = body
        gsub(/[ \t\n]/, "", flat)
        check(body, "adw_preferences_row_set_title", "row")
        check(body, "adw_action_row_set_subtitle", "row")
        check(body, "adw_expander_row_set_subtitle", "row")
        check(body, "adw_preferences_group_set_title", "group")
        check(body, "adw_preferences_group_set_description", "group")
        check(body, "adw_status_page_set_title", "page")
        check(body, "adw_status_page_set_description", "page")
        if (index(flat, "adw_banner_new(") > 0 &&
            index(flat, "adw_banner_set_use_markup(ADW_BANNER(banner),FALSE)") == 0) {
            printf "%s: adw_banner_new(): use clawt_gtk_banner_new()\n", FILENAME
            bad++
        }
        body = ""
    }

    { body = body $0 "\n" }
    /^}/ { finish() }

    END { exit (bad > 0) }
' "${files[@]}"
then
    echo "gtk-markup: OK"
else
    echo "gtk-markup: FAILED -- text that may hold < or & is read as markup" >&2
    exit 1
fi
