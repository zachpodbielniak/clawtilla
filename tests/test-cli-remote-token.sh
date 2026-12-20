#!/usr/bin/env bash
#
# test-cli-remote-token.sh - `remote add` never takes a token in argv
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# VENTURE #798.  `clawtilla remote add NAME HOST --token T` put the
# daemon's owner token -- which opens everything and never expires -- in
# the process table for every user on the machine and in the shell's
# history, and the usage line suggested `--token "$(ssh box clawtilla
# daemon token)"`.  Unknown flags were ignored, so a typo saved a profile
# that was not what was asked for.  Now the token comes from a file, from
# stdin, or from a prompt; `--token` and anything unknown are refused.
#
# Hermetic: `remote` reads and writes only the client's own connections
# file, under a private XDG_CONFIG_HOME; no daemon is reached.

set -u

CDPATH='' cd "$(dirname "$0")/.." || exit 1

cli="${CLAWT_BUILD_DIR:-build/release}/clawtilla"

if [[ ! -x "${cli}" ]]
then
    echo "test-cli-remote-token: ${cli} is not built"
    exit 1
fi

scratch="$(mktemp -d "${TMPDIR:-/tmp}/clawt-remote-XXXXXX")"
trap 'rm -rf "${scratch}"' EXIT

export XDG_CONFIG_HOME="${scratch}/config"
mkdir -p "${XDG_CONFIG_HOME}"
saved="${XDG_CONFIG_HOME}/clawtilla/connections.yaml"
secret='tok-0123456789abcdef0123456789abcdef'
failures=0

fail () {
    if [[ $# -ne 1 ]]
    then
        echo 'fail() requires 1 positional argument'
        exit 1
    fi

    echo "test-cli-remote-token: ${1}"
    failures=$((failures + 1))
}

# --token is refused, says what to use instead, and saves nothing.
if output="$("${cli}" remote add box 127.0.0.1 --token "${secret}" 2>&1)"
then
    fail "--token was accepted"
fi

[[ "${output}" == *"--token-file"* ]] ||
    fail "the --token refusal names no way to give one: ${output}"

[[ -e "${saved}" ]] && grep -q "${secret}" "${saved}" &&
    fail "a refused --token was saved"

# An unknown flag is refused rather than ignored.
if output="$("${cli}" remote add box 127.0.0.1 --tsl 2>&1)"
then
    fail "an unknown flag was accepted"
fi

[[ "${output}" == *"--tsl"* ]] ||
    fail "the refusal does not name the flag: ${output}"

# From a file, whitespace and all.
printf '  %s\n' "${secret}" > "${scratch}/token"

"${cli}" remote add fromfile 127.0.0.1 --token-file "${scratch}/token" \
    >/dev/null 2>&1 || fail "--token-file was refused"

grep -q "${secret}" "${saved}" 2>/dev/null ||
    fail "--token-file did not save the token"

# From stdin, and from the prompt when stdin is not a terminal.
printf '%s\n' "${secret}-2" |
    "${cli}" remote add fromstdin 127.0.0.1 --token-file - >/dev/null 2>&1 ||
    fail "--token-file - was refused"

grep -q "${secret}-2" "${saved}" 2>/dev/null ||
    fail "--token-file - did not save the token"

printf '%s\n' "${secret}-3" |
    "${cli}" remote add asked 127.0.0.1 --ask-token >/dev/null 2>&1 ||
    fail "--ask-token was refused"

grep -q "${secret}-3" "${saved}" 2>/dev/null ||
    fail "--ask-token did not save the token"

# The global --host takes --token-file too; a missing one is named before
# anything is dialled.
if output="$("${cli}" --host 127.0.0.1 --token-file "${scratch}/absent" \
    status 2>&1)"
then
    fail "--token-file naming a missing file was accepted"
fi

[[ "${output}" == *"absent"* ]] ||
    fail "the missing --token-file is not named: ${output}"

if [[ ${failures} -ne 0 ]]
then
    echo "test-cli-remote-token: ${failures} failure(s)"
    exit 1
fi

echo "test-cli-remote-token: OK"
