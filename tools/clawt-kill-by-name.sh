#!/usr/bin/env bash
#
# clawt-kill-by-name.sh - Refuses a script that stops a program by its name
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# The person running the tests has a clawtilla-gtk, a clawtillad and a
# browser of their own open.  tests/test-gtk-rooms.sh stopped its client
# with `pkill -x clawtilla-gtk`, which closed theirs as well; and it asked
# `pgrep -x` whether its client was still up, which theirs answered yes to
# (VENTURE #1034).  So under tests/ and tools/, and in the makefiles, a
# program is stopped, and asked after, by the pid the script started:
#
#   thing & pid=$!       kill "${pid}"       kill -0 "${pid}"
#
# Refused: pkill, pgrep, killall, pidof, xkill, `fuser -k`, a kill fed from
# ps, and systemctl stopping a clawtilla unit.  pkill and pgrep with -P,
# the children of one pid, are allowed.  Comments are not read.  It reads
# one command at a time, so a name built up in a variable gets past it.
#
# Usage: clawt-kill-by-name.sh [file...]

set -euo pipefail

root="$(CDPATH='' cd "$(dirname "${0}")/.." && pwd)"

if [[ $# -gt 0 ]]
then
    files=("$@")
else
    # -I leaves out pictures and archives; this file names what it refuses
    mapfile -t files < <(
        cd "${root}"
        grep -rIl '' tests tools Makefile ./*.mk |
            grep -vx 'tools/clawt-kill-by-name.sh' | sort)
    cd "${root}"
fi

if [[ ${#files[@]} -eq 0 ]]
then
    echo "kill-by-name: no files to check" >&2
    exit 1
fi

if awk '
    # "-" may come before one: a makefile writes "-pkill"
    function has(text, word) {
        return text ~ ("(^|[^A-Za-z0-9_])" word "([^A-Za-z0-9_-]|$)")
    }

    function judge(command) {
        if (has(command, "(pkill|pgrep)") &&
            command !~ /[ ]-[A-Za-z0-9]*P([ 0-9"$]|$)/) return 1
        if (has(command, "(killall5?|pidof|xkill)")) return 1
        if (has(command, "fuser") && command ~ /[ ]-[A-Za-z]*k/) return 1
        if (has(command, "systemctl") &&
            command ~ /(stop|restart|kill).*clawtilla/) return 1
        return 0
    }

    function check(line,    n, i, commands) {
        gsub(/\t/, " ", line)
        if (FILENAME ~ /\.[ch]$/) {
            if (line ~ /^ *(\/\*|\*)/) return
        } else {
            sub(/^ *#.*/, "", line)
            sub(/ #.*/, "", line)
        }

        # a pid read out of ps is a name looked up by hand
        if ((has(line, "ps") && line ~ /xargs[^|;]*kill/) ||
            line ~ /kill[^;|]*(\$\(|`) *ps /) {
            report(); return
        }

        n = split(line, commands, /[;|&]+/)
        for (i = 1; i <= n; i++)
            if (judge(commands[i])) { report(); return }
    }

    function report() {
        printf "%s:%d: %s\n", FILENAME, at, whole
        bad++
    }

    FNR == 1 { held = "" }
    {
        if (held == "") at = FNR
        whole = held $0
        if (whole ~ /\\$/) { held = substr(whole, 1, length(whole) - 1); next }
        held = ""
        check(whole)
    }

    END { exit (bad > 0) }
' "${files[@]}"
then
    echo "kill-by-name: OK (${#files[@]} files)"
else
    echo "kill-by-name: FAILED -- stop the pid you started, not every program of that name" >&2
    exit 1
fi
