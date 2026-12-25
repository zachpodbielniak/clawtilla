#!/usr/bin/env bash
#
# test-cli-args.sh - What the CLI says about a command line it cannot run.
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# Global options are parsed from a copy of argv, and when no known verb
# followed them argv itself was never updated -- so `clawtilla -s SOCK
# list` answered "unknown command '-s'", naming the one word that had been
# understood and sending the reader to look at the socket flag. Found by
# typing it during a live check.
#
# Hermetic: an unknown command is refused before any connection is made,
# so no daemon is needed and the socket named need not exist.

set -u

CDPATH='' cd "$(dirname "$0")/.." || exit 1

# The build under test: `make test` passes its own, so a release run never
# checks a stale debug binary or the other way round.
cli="${CLAWT_BUILD_DIR:-build/release}/clawtilla"

if [[ ! -x "${cli}" ]]
then
    echo "test-cli-args: ${cli} is not built"
    exit 1
fi

failures=0

check () {
    if [[ $# -ne 2 ]]
    then
        echo "\`check()\` requires 2 positional arguments"
        echo 'check <expected-word> <args...as one string>'
        exit 1
    fi

    local expected="${1}"
    local args="${2}"
    local output

    # shellcheck disable=SC2086
    output="$("${cli}" ${args} 2>&1)"

    if [[ "${output}" != *"unknown command '${expected}'"* ]]
    then
        echo "test-cli-args: '${args}' should name '${expected}', said: ${output}"
        failures=$((failures + 1))
    fi
}

check list "list"
check list "-s /nonexistent/d.sock list"
check list "--socket=/nonexistent/d.sock list"
check frobnicate "-s /nonexistent/d.sock frobnicate extra words"

# Non-ASCII survives the trip to the terminal.  Without setlocale() the
# CLI ran in the "C" locale, and GLib converts what g_print()/g_printerr()
# write to a *terminal* into that locale's ASCII, every other character
# becoming '?': `device pair --qr` drew its QR code as a field of question
# marks.  Only a tty shows it -- a pipe or file gets the bytes untouched --
# so the CLI runs under script(1) for a pseudo-terminal.  An unknown verb
# is echoed back, which is the hermetic way to see it.  C.UTF-8 is built
# into glibc, so no locale package is needed.
if command -v script > /dev/null
then
    utf8_output="$(LC_ALL=C.UTF-8 script -qec "${cli} frobnicaté" /dev/null 2>&1)"

    if [[ "${utf8_output}" != *"unknown command 'frobnicaté'"* ]]
    then
        echo "test-cli-args: a UTF-8 word came back mangled on a terminal: ${utf8_output}"
        failures=$((failures + 1))
    fi
else
    echo "test-cli-args: script(1) not found (util-linux); terminal UTF-8 check skipped"
fi

#
# The notification verbs (docs/clients.org, "Notifications") read their
# own arguments before they reach for a daemon, so these need none: help
# is asked for with --help and exits 0, and a mute length that does not
# parse is refused with the usage rather than sent -- regressing that
# mutes for two minutes when somebody typed "2hours".
#
check_usage () {
    if [[ $# -ne 3 ]]
    then
        echo "\`check_usage()\` requires 3 positional arguments"
        echo 'check_usage <expected-rc> <expected-text> <args...as one string>'
        exit 1
    fi

    local expected_rc="${1}"
    local expected="${2}"
    local args="${3}"
    local output
    local rc

    # shellcheck disable=SC2086
    output="$("${cli}" -s /nonexistent/d.sock ${args} 2>&1)"
    rc=$?

    if [[ ${rc} -ne ${expected_rc} || "${output}" != *"${expected}"* ]]
    then
        echo "test-cli-args: '${args}' should exit ${expected_rc} saying '${expected}', exited ${rc}: ${output}"
        failures=$((failures + 1))
    fi
}

check_usage 0 "--for DURATION" "mute --help"
check_usage 1 "--for DURATION" "mute scout --for 2hours"
check_usage 1 "--for DURATION" "mute scout --for"
check_usage 1 "clawtilla unmute <agent>" "unmute"
check_usage 0 "notices dismiss <ID>" "notices --help"
check_usage 1 "notices dismiss <ID>" "notices dismiss"

# VENTURE #1002: a word `notices` does not read is refused.  `notices
# clear scout` cleared every agent's.
check_usage 1 "'scout' is not something" "notices clear scout"
check_usage 1 "'scout' is not something" "notices list scout"
check_usage 1 "notices read <ID|--all>" "notices read --all --agent scout"
check_usage 1 "notices read <ID|--all>" "notices read 4 --all"
check_usage 1 "'5' is not something" "notices dismiss 4 5"

# What `history` did not read was taken for a listing, so a restore with
# its number forgotten said "No versions kept yet." and exited 0.
check_usage 1 "takes the number of a version" "history restore"
check_usage 1 "takes the number of a version" "history show"
check_usage 1 "does not take '2'" "history restore 1 2"
check_usage 1 "unknown history command 'shwo'" "history shwo 1"
check_usage 1 "'1x' is not the number" "history restore 1x"
check_usage 1 "'x' is not the number" "history diff 1 x"
check_usage 0 "history restore <id>" "history --help"

# `agent face` (0.53.0): the shape list and a shape's SVG need no daemon,
# so they are answered against a socket that does not exist; a colour
# that is not hex is refused rather than written into the markup.
check_usage 0 "squircle" "agent face --list"
check_usage 0 "initials" "agent face --list"
check_usage 0 "<svg " "agent face --svg cloud --size 48"
check_usage 0 'fill="#22b573"' "agent face --svg cloud --color #22b573"
check_usage 1 "is not a colour" "agent face --svg cloud --color red"
check_usage 1 "clawtilla agent face <agent>" "agent face"
check_usage 0 "--color HEX|auto" "agent face --help"

#
# VENTURE #908.  Each of these is refused before any connection is made.
#
check_raw () {
    if [[ $# -ne 3 ]]
    then
        echo "\`check_raw()\` requires 3 positional arguments"
        echo 'check_raw <expected-rc> <expected-text> <args...as one string>'
        exit 1
    fi

    local expected_rc="${1}"
    local expected="${2}"
    local args="${3}"
    local output
    local rc

    # shellcheck disable=SC2086
    output="$(XDG_CONFIG_HOME=/nonexistent EDITOR=false "${cli}" ${args} 2>&1)"
    rc=$?

    if [[ ${rc} -ne ${expected_rc} || "${output}" != *"${expected}"* ]]
    then
        echo "test-cli-args: '${args}' should exit ${expected_rc} saying '${expected}', exited ${rc}: ${output}"
        failures=$((failures + 1))
    fi
}

# Item 4: an option's value that spells a verb is the value, not the verb.
check_raw 1 "no saved connection called 'office'" "-p office status"
check_raw 1 "no saved connection called 'remote'" "--profile remote status"

# Item 1: config edit cannot edit the file a remote daemon reads, nor
# know a -s daemon's file without -c.
check_raw 1 "opens this machine's file" "-H 192.0.2.1 config edit"
check_raw 1 "give it with -c" "-s /nonexistent/d.sock config edit"

# Item 2: cp's local side is the daemon's machine; refused when remote.
check_raw 1 "is not on this machine" "-H 192.0.2.1 cp notes.org scout:/mnt/clawtilla/exchange/scout/"

# VENTURE #1002: what reads this machine's files does not answer for a
# daemon on another one, nor for a connection nobody saved.
#
# With a HOME and a runtime directory that are not there: a build without
# the refusal would read the operator's fleet, and sentinel writes to it.
export HOME=/nonexistent XDG_RUNTIME_DIR=/nonexistent
for local_only in "cost --chart" "cost --task t1" "cost --by agent,tag" \
    "why --cost ${BASH_SOURCE[0]}:1" "sentinel" "backup list"
do
    check_raw 1 "this machine's own files" "-H 192.0.2.1 ${local_only}"
    check_raw 1 "no saved connection called 'nope'" "-p nope ${local_only}"
done
check_raw 1 "run it there" "-H 192.0.2.1 account login work"
check_raw 1 "run it there" "-H 192.0.2.1 skill edit review"

# A port is whole and in range; 70000 was cast to 4464 and dialled.
for port in 70000 0 -1 65536
do
    check_raw 1 "--port is a whole number from 1 to 65535" \
        "-H 192.0.2.1 --port ${port} status"
done

for client in "clawtilla-web --daemon-port" "clawtilla-gtk --port"
do
    program="${cli%/*}/${client% *}"
    # The GTK client is not built without libadwaita.
    [[ -x "${program}" ]] || continue
    output="$(timeout 20 "${program}" --host 192.0.2.1 "${client#* }" 70000 2>&1)"
    if [[ $? -ne 1 || "${output}" != *"must be between 1 and 65535"* ]]
    then
        echo "test-cli-args: ${client} 70000 should be refused: ${output}"
        failures=$((failures + 1))
    fi
done

# A number that is not one was 0, and sentinel wrote a report by it.
check_raw 1 "--days is a whole number" "sentinel --days l0 --output -"
check_raw 1 "--daily-spend is a whole number" "sentinel --daily-spend 5usd --output -"
check_raw 1 "--size is a whole number" "agent face --svg cloud --size big"

# The unit runs the file its times were read from, by its whole path and
# spelled for systemd, where %, $, a quote and a backslash mean something.
fixture="$(mktemp -d "${TMPDIR:-/tmp}/clawt-cli-args-XXXXXX")"
trap 'rm -rf -- "${fixture}"' EXIT
cli_path="$(realpath "${cli}")"
mkdir "${fixture}/a b%\$c\"d"
unit_config="${fixture}/a b%\$c\"d/fleet.yaml"
printf 'daemon:\n  watchdog_seconds: 77\n' > "${unit_config}"
check_unit () {
    if [[ $# -ne 2 ]]
    then
        echo "\`check_unit()\` requires 2 positional arguments"
        echo 'check_unit <expected --config word> <unit text>'
        exit 1
    fi

    if [[ "${2}" != *"clawtillad --foreground --config ${1}"$'\n'* ]]
    then
        echo "test-cli-args: the unit should run --config ${1}: ${2}"
        failures=$((failures + 1))
    fi
}

# shellcheck disable=SC2016 # the dollar is part of the name
unit="$(cd "${fixture}" && "${cli_path}" -c './a b%$c"d/fleet.yaml' --generate-systemd-service)"
check_unit "\"$(realpath "${fixture}")/a b%%\$\$c\\\"d/fleet.yaml\"" "${unit}"
if [[ "${unit}" != *$'\nWatchdogSec=77\n'* ]]
then
    echo "test-cli-args: the unit's times are not from the file named: ${unit}"
    failures=$((failures + 1))
fi
check_unit '%h/.clawtilla/config.yaml' "$("${cli}" --generate-systemd-service)"

# Every option the documentation gives a command of plain_commands[] is one
# that command takes.  The table says which words each command knows, and a
# row that forgot one refused `agent list --json`, which three documents
# teach and scripts used.  The names come from the table and the options
# from the documents, so neither is written down again here.  Nothing is
# reached: the words are checked first, and no daemon is at that socket.
documented=0
while IFS= read -r command
do
    while IFS= read -r option
    do
        documented=$((documented + 1))
        # shellcheck disable=SC2086 # the command is its words
        output="$(HOME="${fixture}" timeout 20 "${cli_path}" \
                      -s "${fixture}/none.sock" ${command} "${option}" \
                      < /dev/null 2>&1)"
        if [[ "${output}" == *"does not take '${option}'"* ]]
        then
            echo "test-cli-args: '${command} ${option}' is documented and refused"
            failures=$((failures + 1))
        fi
    done < <(grep -hoE "(^|[~\`/]|clawtilla )${command}( [^~\`|]*)?" docs/clients.org \
                 data/skills/clawtilla/references/{cli,cli-2,clients}.md \
             | grep -oE -- '--[a-z][a-z-]*' | sort -u)
done < <(sed -n '/plain_commands\[\] = {/,/^};/s/^    { "\([^"]*\)".*/\1/p' \
             clients/cli/main.c)

# Two rows are enough to know the search works: `decision list`, the third,
# reads its own options since it has a page to ask for (0.105.0).
if [[ ${documented} -lt 2 ]]
then
    echo "test-cli-args: only ${documented} documented options were found"
    failures=$((failures + 1))
fi

for option in --help -h --license
do
    if ! "${cli_path}" routine test "${option}" > /dev/null 2>&1
    then
        echo "test-cli-args: 'routine test ${option}' is refused"
        failures=$((failures + 1))
    fi
done

if [[ ${failures} -ne 0 ]]
then
    exit 1
fi

echo "test-cli-args: ok"
