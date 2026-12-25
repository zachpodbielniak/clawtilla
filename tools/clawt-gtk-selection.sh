#!/usr/bin/env bash
#
# clawt-gtk-selection.sh - The selection, read after the main loop has run
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# A request from the GTK client runs the main loop until it is answered,
# so another agent, room or session can be chosen inside it.  A handler
# that then reads the selection acts on whatever is on screen by that
# time: Save wrote one agent's settings onto another, and /session new
# opened the session on whoever had been clicked meanwhile (VENTURE #998,
# #1035).  Nothing in a build says so, and it works on a fast daemon.
#
# So in a function, once anything that waits has been called, the
# selection may only be compared with what was captured before:
#
#   ClawtGtkPlace      taken before the request, asked afterwards with
#                      clawt_gtk_place_holds() and the others beside it
#   g_strcmp0(...)     the selection against a copy; what follows it may
#                      read the selection again, up to the next wait
#   history_generation a load of the transcript that is no longer the
#                      newest returns; every change of selection begins one
#
# "Anything that waits" is worked out: every function here that reaches a
# request, through however many others.  A dialog's response handler gets
# no first read either, because the dialog was open for as long as
# somebody liked.  Where the selection of that moment is meant, a comment
# saying "selection-now: WHY" says so, up to the next wait.
#
# What it cannot see: a selection read through a helper that returns it,
# a borrowed pointer to it kept in a variable, a wait at the end of a loop
# before a read at its top, a wait reached through a function pointer, and
# whether the comparison compares the right things.
#
# Usage: clawt-gtk-selection.sh [file...]   (default: clients/gtk/*.c)

set -euo pipefail

files=("$@")

if [[ ${#files[@]} -eq 0 ]]
then
    files=(clients/gtk/*.c)
fi

if [[ ! -e "${files[0]}" ]]
then
    echo "gtk-selection: no sources to check" >&2
    exit 1
fi

if awk '
    # One line of a file without its comments and string contents.  The
    # state of a comment carries over to the next line; a marker inside
    # one stays, as a word of its own.
    function bare(line,    out, i, c, two) {
        if (line ~ /selection-now: +[^ *]/) marked = 1
        out = ""
        for (i = 1; i <= length(line); i++) {
            c = substr(line, i, 1); two = substr(line, i, 2)
            if (comment) {
                if (two == "*/") {
                    comment = 0; i++
                    if (marked) { out = out " SELECTION_NOW; "; marked = 0 }
                }
            } else if (quote != "") {
                if (c == "\\") i++
                else if (c == quote) { quote = ""; out = out c }
            } else if (two == "/*") {
                comment = 1; i++
            } else {
                if (c == "\"" || c == "\047") quote = c
                out = out c
            }
        }
        return out
    }

    # The functions a body calls, once each.
    function calls_of(id, text,    word, at) {
        while ((at = match(text, /[a-z_][a-zA-Z0-9_]*[ ]*\(/)) > 0) {
            word = substr(text, at, RLENGTH - 1)
            sub(/ +$/, "", word)
            if (!((id, word) in called)) {
                called[id, word] = 1
                calls[id] = calls[id] " " word
            }
            text = substr(text, at + RLENGTH)
        }
    }

    # Whether calling @name from @file can run the main loop.
    function waits(file, name) {
        if ((file, name) in defined) return ((file, name) in waiting)
        return (name in waiting_global)
    }

    function has_wait(file, text,    word, at) {
        while ((at = match(text, /[a-z_][a-zA-Z0-9_]*[ ]*\(/)) > 0) {
            word = substr(text, at, RLENGTH - 1)
            sub(/ +$/, "", word)
            if (waits(file, word)) { waiter = word; return 1 }
            text = substr(text, at + RLENGTH)
        }
        return 0
    }

    # Letting go of the selection acts on nobody.
    function cleared(piece) {
        return piece ~ /^(g_clear_pointer *\(&|g_free *\()self->selected_[a-z_]*(, *g_free)?\)$/
    }

    function judge(id,    file, name, body, i, c, piece, line, waited, depth,
                   states, left, now, start, dialog) {
        split(id, part, SUBSEP); file = part[1]; name = part[2]
        body = bodies[id]; line = lines[id]; start = line
        dialog = (heads[id] ~ /AdwAlertDialog *\*/ && name ~ /^on_/)
        waited = dialog; after = "the dialog"; depth = 0; piece = ""; left = 0
        for (i = 1; i <= length(body); i++) {
            c = substr(body, i, 1)
            if (c == "\n") line++
            if (c != ";" && c != "{" && c != "}") {
                if (piece == "" && c ~ /[ \t\n]/) continue
                if (piece == "") start = line
                piece = piece (c == "\n" ? " " : c)
                continue
            }
            if (piece == "SELECTION_NOW") {
                waited = 0; piece = ""; continue
            }
            if (piece != "") {
                # the other arm of an "if" did not run what the first did
                if (piece ~ /^else/) {
                    so_far[depth] = so_far[depth] || waited
                    waited = before[depth]
                } else {
                    waited = waited || so_far[depth]
                    so_far[depth] = 0
                }
                if (piece ~ SELECTED && !cleared(piece)) {
                    if (piece ~ /g_strcmp0 *\(/) waited = 0
                    else if (waited) {
                        printf "%s:%d: %s() after %s(): %s\n", file, start,
                               name, after, substr(piece, 1, 90)
                        bad++
                    }
                }
                if (piece ~ /clawt_gtk_place_[a-z_]*holds *\(/ ||
                    piece ~ /session_is_open *\(/ ||
                    piece ~ /generation *!= *(self->history_|[*]view->)generation/)
                    waited = 0
                if (piece ~ /^if/ && c == ";") before[depth] = waited
                left = (piece ~ /(^|[^a-zA-Z_])(return|continue|break|goto)([^a-zA-Z_]|$)/)
                if (!left && has_wait(file, piece)) {
                    waited = 1; after = waiter
                }
                if (piece ~ /^(else +)?if/ && c == "{") before[depth] = waited
                # an unbraced "if (...) return" leaves nothing behind it
                if (left && piece ~ /^(if|else|for|while)/) left = 0
            }
            piece = ""
            if (c == "{") {
                states[++depth] = waited; left = 0
                before[depth] = waited; so_far[depth] = 0
            } else if (c == "}" && depth > 0) {
                waited = waited || so_far[depth]
                waited = left ? states[depth] : (waited || states[depth])
                depth--; left = 0
            }
        }
    }

    BEGIN {
        SELECTED = "->(selected_agent|selected_room|selected_room_entry|" \
                   "selected_session|selected_session_sid|" \
                   "selected_session_name|selected_conversation)([^a-z_]|$)"
        split("clawt_window_request clawt_window_request_quiet " \
              "clawt_window_ask_stop clawt_gtk_request " \
              "clawt_client_request clawt_client_request_full " \
              "g_main_context_iteration", seeds, " ")
        for (i in seeds) waiting_global[seeds[i]] = 1
    }

    FNR == 1 { comment = 0; quote = ""; marked = 0; inside = 0; head = "" }

    {
        text = bare($0)
        if (inside) {
            if ($0 ~ /^}/) {
                inside = 0
                bodies[id] = body
                calls_of(id, body)
            } else {
                body = body text "\n"
            }
            next
        }
        if (text ~ /^{/) {
            if (match(head, /[a-z_][a-zA-Z0-9_]* *\(/)) {
                name = substr(head, RSTART, RLENGTH - 1)
                sub(/ +$/, "", name)
                id = FILENAME SUBSEP name
                order[++count] = id
                defined[FILENAME, name] = 1
                shared[id] = (head !~ /(^| )static /)
                heads[id] = head; lines[id] = FNR + 1
                body = ""; inside = 1
            }
            head = ""
            next
        }
        if (text ~ /[;}]/ || text ~ /^#/) head = ""
        else head = head " " text
    }

    END {
        do {
            grew = 0
            for (i = 1; i <= count; i++) {
                id = order[i]
                split(id, part, SUBSEP)
                if ((part[1], part[2]) in waiting) continue
                n = split(calls[id], word, " ")
                for (j = 1; j <= n; j++) {
                    if (word[j] == part[2] || !waits(part[1], word[j])) continue
                    waiting[part[1], part[2]] = 1
                    if (shared[id]) waiting_global[part[2]] = 1
                    grew = 1
                    break
                }
            }
        } while (grew)
        for (i = 1; i <= count; i++) judge(order[i])
        if (count == 0) { print "no function was found"; bad++ }
        exit (bad > 0)
    }
' "${files[@]}"
then
    echo "gtk-selection: OK"
else
    echo "gtk-selection: FAILED -- the selection is read after a wait" >&2
    exit 1
fi
