#!/usr/bin/env bash
#
# test-kill-by-name.sh - No test or tool stops the operator's own programs
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# tests/, tools/ and the makefiles pass tools/clawt-kill-by-name.sh, and
# the check itself is shown to fail.
#
# Hermetic: reads files and runs none of what is in them.

set -euo pipefail

root="$(CDPATH='' cd "$(dirname "${0}")/.." && pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/clawt-kill-by-name-XXXXXX")"
trap 'rm -rf "${work}"' EXIT
failed=0

# check <pass|fail> <file name> <text>: one file, judged.  A leading @ in
# the text stands for the p of a refused name, so that this file is not
# refused itself.
check () {
    local want="${1}"
    local file="${work}/${2}"
    local got="pass"

    printf '%s\n' "${3//@/p}" > "${file}"
    bash "${root}/tools/clawt-kill-by-name.sh" "${file}" \
        > "${work}/log" 2>&1 || got="fail"

    if [[ "${got}" != "${want}" ]]
    then
        echo "kill-by-name test: wanted ${want}, got ${got}: ${3}" >&2
        failed=1
    fi
}

# shellcheck disable=SC2016  # the text is a script, not run here
{
check fail a.sh '    @kill -x clawtilla-gtk 2>/dev/null || true'
check fail b.sh '@kill -f "clawtillad --config $RUN/config.yaml"'
check fail c.sh '@grep -x clawtilla-gtk >/dev/null || fail "gone"'
check fail d.sh 'true && kill $(@idof clawtillad)'
check fail e.sh 'kill -9 $(@s ax)'
check fail f.sh '@s ax | grep gsurf | xargs -r kill'
check fail g.sh $'timeout 5 \\\n    @kill gsurf'
check fail h.sh 'systemctl --user sto@ clawtilla'
check fail i.c '	g_spawn_command_line_sync("@kill gsurf", NULL, NULL, NULL, NULL);'
check fail j.mk '	-@kill -x clawtillad'

check pass k.sh '"$BUILD/clawtillad" & pid=$!; kill "$pid"; kill -0 "$pid"'
check pass l.sh '# never @kill gsurf'
check pass m.sh 'kill "$pid"    # not @kill'
check pass n.sh 'for child in $(@grep -P "$pid"); do kill "$child"; done'
check pass o.c ' * leaving clawtilla for @grep and /proc'
check pass p.sh 'echo "${skill_name}" > /dev/null; @s -o pid= "$pid"'
}

[[ ${failed} -eq 0 ]] || exit 1

bash "${root}/tools/clawt-kill-by-name.sh"
echo "kill-by-name test: OK"
