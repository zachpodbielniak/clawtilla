#!/usr/bin/env bash
#
# clawt-test-children.sh - Fail when a test left a process running
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# clawt-test-litter.sh checks that a green test left no directory behind.
# This is the same check for processes (VENTURE #599).  The fake agents
# under tests/fixtures/ stayed alive by backgrounding a `sleep 600` and
# exiting on SIGTERM without it: the shell got the daemon's death signal
# and went, and the sleep it had forked -- which PR_SET_PDEATHSIG does
# not reach, since the setting is not inherited across fork -- was
# reparented to init.  114 of them had piled up in one worktree before
# anybody looked, every one from a run that reported all tests passed.
#
# A process belongs to the test when either is true:
#
#   - it is still in the test's process group.  `timeout` makes one for
#     each test, and a child keeps it unless it asks for another; or
#   - its environment names the test's private TMPDIR, or a HOME under
#     it (clawt_test_init() makes one there, and an agent's environment
#     is an allowlist that keeps HOME and drops TMPDIR).
#
# What it cannot see: a process that left the group (bwrap
# --new-session, clawt_run_argv_bounded()'s own group) *and* carries
# neither variable -- for instance an agent started by a test that does
# not call clawt_test_init(), whose HOME is the run's shared no-home.
#
# A process found is given a few seconds to go, because a child told to
# stop by its parent's death is still running its SIGTERM handler when
# the test's own exit status arrives.  Whatever is still there after that
# is named, with its command line, and then killed by pid -- it is this
# run's, and leaving it would make the next run's count a lie.
#
# Usage: clawt-test-children.sh check <test-tmpdir> <process-group>
#   -h, --help    this text
#   --license     the licence
#
# Exits 0 when nothing is left, 1 when something was (and was killed).

set -u

readonly GRACE_STEPS=50   # of 0.1 s: five seconds in all

usage () {
	sed -n '/^# Usage:/,/^#   --license/p' "${0}" | sed 's/^# \{0,1\}//'
	echo
	echo 'Examples:'
	echo '  tools/clawt-test-children.sh check /tmp/clawt-run-abc123/7 41234'
}

license () {
	echo 'clawt-test-children.sh -- part of clawtilla'
	echo 'SPDX-License-Identifier: AGPL-3.0-or-later'
	echo 'This program is free software: you can redistribute it and/or modify it'
	echo 'under the terms of the GNU Affero General Public License, version 3 or'
	echo '(at your option) any later version.'
}

# Every live process in @2's group or carrying @1 in TMPDIR or HOME, one
# pid a line.  Zombies are left out: they are already gone, and their
# parent reaping them is not ours to wait for.
find_children () {
	local tmp="${1}"
	local group="${2}"

	{
		# The group, from /proc/<pid>/stat: fields after the last ')',
		# which is where a comm with spaces or parentheses ends.
		awk -v group="${group}" '
			FNR == 1 {
				line = $0
				sub(/^.*\) /, "", line)
				split(line, field, " ")
				if (field[1] != "Z" && field[3] == group) {
					pid = FILENAME
					sub(/^\/proc\//, "", pid)
					sub(/\/stat$/, "", pid)
					print pid
				}
			}' /proc/[0-9]*/stat 2> /dev/null

		# The environment: NUL-separated, so -z makes each variable a
		# line.  Unreadable ones (other users, vanished) are skipped.
		grep -lsazP "^(?:TMPDIR=\\Q${tmp}\\E\$|HOME=\\Q${tmp}\\E/)" \
			/proc/[0-9]*/environ 2> /dev/null |
			tr '\0' '\n' | sed -n 's|^/proc/\([0-9]*\)/environ$|\1|p'
	} | sort -un | while read -r pid
	do
		# Never ourselves or the shells running this.
		[[ "${pid}" == "$$" || "${pid}" == "${BASHPID}" ]] && continue
		[[ "$(awk '{ print $3 }' "/proc/${pid}/stat" 2> /dev/null)" == 'Z' ]] &&
			continue
		[[ -e "/proc/${pid}" ]] && echo "${pid}"
	done
}

check () {
	local tmp="${1}"
	local group="${2}"
	local -a left=()
	local step=0
	local pid

	mapfile -t left < <(find_children "${tmp}" "${group}")

	# Bounded: a child running its SIGTERM handler is given the grace,
	# and one that ignores the signal is not waited on for ever.
	while [[ "${#left[@]}" -gt 0 && "${step}" -lt "${GRACE_STEPS}" ]]
	do
		sleep 0.1
		step=$((step + 1))
		mapfile -t left < <(find_children "${tmp}" "${group}")
	done

	[[ "${#left[@]}" -eq 0 ]] && return 0

	echo "test-children: the test exited and left ${#left[@]} process(es) running:"
	for pid in "${left[@]}"
	do
		printf '  pid %s: %s\n' "${pid}" \
			"$(tr '\0' ' ' < "/proc/${pid}/cmdline" 2> /dev/null)"
	done

	for pid in "${left[@]}"
	do
		kill -TERM "${pid}" 2> /dev/null
	done
	sleep 0.5
	for pid in "${left[@]}"
	do
		kill -KILL "${pid}" 2> /dev/null
	done

	return 1
}

main () {
	case "${1:-}" in
		-h|--help)
			usage
			return 0
			;;
		--license)
			license
			return 0
			;;
		check)
			if [[ $# -ne 3 || -z "${2}" || -z "${3}" ]]
			then
				usage >&2
				return 2
			fi
			check "${2}" "${3}"
			;;
		*)
			usage >&2
			return 2
			;;
	esac
}

main "$@"
