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
#            use-markup FALSE on that row, in the function that sets it --
#            on the row the variable holds then: a second one made into
#            the same variable starts over
#   groups   clawt_gtk_group_set_title(), clawt_gtk_group_set_description()
#   banners  clawt_gtk_banner_new()
#   toasts   clawt_gtk_toast_new()
#   pages    g_markup_escape_text() into a variable called `escaped`
#   labels   and tooltips given markup on purpose: `escaped`, or `markup`
#            that pango_parse_markup() has accepted in that function
#
# The same properties set through g_object_new() are read the same way.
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

    # The part of @body about the widget that @widget holds at @pos: from
    # the last time the variable was given one to the next.
    function era(body, widget, pos,    from, to, rest, at, base) {
        gsub(/[^a-zA-Z0-9_]/, ".", widget)
        from = 1; to = length(body); base = 0; rest = body
        while ((at = match(rest, "(^|[^a-zA-Z0-9_>.])" widget "[ \t\n]*=[ \t\n]*[^= \t\n]")) > 0) {
            if (base + at > pos) { to = base + at; break }
            from = base + at
            base += at + RLENGTH - 2
            rest = substr(body, base + 1)
        }
        return substr(body, from, to - from + 1)
    }

    # What follows @key in the arguments of a g_object_new(), or "".
    function property(args, key,    at, rest) {
        at = index(args, "\"" key "\"")
        if (at == 0) return ""
        rest = substr(args, at + length(key) + 2)
        sub(/^ *, */, "", rest)
        return substr(rest, 1, first_comma(rest) - (first_comma(rest) < length(rest)))
    }

    function check_built(body,    rest, at, args, key, n, names, value, i) {
        n = split("title subtitle description", names, " ")
        rest = body
        while ((at = match(rest, /g_object_new[ ]*\(/)) > 0) {
            args = arguments(substr(rest, at + RLENGTH - 1))
            rest = substr(rest, at + RLENGTH)
            if (args !~ /^ *ADW_TYPE_[A-Z_]*(ROW|GROUP|BANNER|STATUS_PAGE|TOAST) *,/) continue
            if (args ~ /"use-markup" *, *FALSE/) continue
            for (i = 1; i <= n; i++) {
                value = property(args, names[i])
                if (value == "" || ours(value) || value ~ /^ *escaped *$/) continue
                printf "%s: g_object_new(... \"%s\"): %s\n", FILENAME, names[i], value
                bad++
            }
        }
    }

    function check(body, call, kind,    rest, at, args, comma, widget, value, plain, gone, flat) {
        rest = body; gone = 0
        while ((at = match(rest, call "[ ]*\\(")) > 0) {
            args = arguments(substr(rest, at + RLENGTH - 1))
            comma = first_comma(args)
            widget = substr(args, 1, comma - 1)
            value = substr(args, comma + 1)
            sub(/^[^(]*\(/, "", widget); sub(/\) *$/, "", widget)
            gsub(/ /, "", widget)
            plain = ours(value)
            flat = kind == "row" ? era(body, widget, gone + at) : ""
            gsub(/[ \t\n]/, "", flat)
            if (!plain && kind == "row")
                plain = index(body, "ADW_IS_PREFERENCES_ROW(" widget ")") > 0 ||
                        index(flat, "use_markup(ADW_PREFERENCES_ROW(" widget "),FALSE") > 0 ||
                        index(flat, widget "=clawt_gtk_combo_row_new(") > 0 ||
                        index(flat, "clawt_gtk_set_row_text(" widget ",") > 0 ||
                        index(body, "plain-row: " widget) > 0 ||
                        index(widget, "->") > 0 && made_plain(widget)
            if (!plain && kind != "row")
                plain = value ~ /^ *escaped *$/ ||
                        kind == "label" && value ~ /^ *markup *$/ &&
                        body ~ /pango_parse_markup[ ]*\([ \t\n]*markup/
            if (!plain) {
                printf "%s: %s(%s): %s\n", FILENAME, call, widget, value
                bad++
            }
            gone += at + length(call)
            rest = substr(body, gone + 1)
        }
    }

    # The three helpers everybody else goes through are clawt-window.c`s.
    function finish(    flat, rest, at, args) {
        flat = body
        gsub(/[ \t\n]/, "", flat)
        check(body, "adw_preferences_row_set_title", "row")
        check(body, "adw_action_row_set_subtitle", "row")
        check(body, "adw_expander_row_set_subtitle", "row")
        check(body, "adw_preferences_group_set_title", "group")
        check(body, "adw_preferences_group_set_description", "group")
        check(body, "adw_status_page_set_title", "page")
        check(body, "adw_status_page_set_description", "page")
        check(body, "gtk_widget_set_tooltip_markup", "label")
        check(body, "gtk_label_set_markup", "label")
        check_built(body)
        rest = body
        while ((at = match(rest, /adw_toast_new[ ]*\(/)) > 0) {
            args = arguments(substr(rest, at + RLENGTH - 1))
            if (!ours(args)) {
                printf "%s: adw_toast_new(%s): use clawt_gtk_toast_new()\n", FILENAME, args
                bad++
            }
            rest = substr(rest, at + RLENGTH)
        }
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
