#!/usr/bin/env bash
#
# clawt-gate.sh - The release gate, in order, stopping at the first failure
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# AGENTS.md ("Versioning") tags a release only after five commands pass
# with zero warnings.  Typed by hand they were run as one long `&&`
# chain, or not: a chain somebody split to save a minute ran a
# half-hour suite past a failed build, and nothing recorded how long
# each step took, so nobody could say where the 36 minutes went
# (VENTURE #426).
#
# This runs the same steps, in the same order, each into its own log
# under build/gate/, and stops at the first that fails -- a non-zero
# exit *or* a compiler warning, because the gate's claim is "zero
# warnings" and make exits 0 on a warning.  It ends with each step's wall
# time, so the next person asking "why is the gate slow" has numbers.
#
# Usage: clawt-gate.sh [-j N] [--from STEP]
#
#   -j, --jobs N   make -j for the build steps and binaries at once for
#                  the test steps (default: nproc)
#   --from STEP    start at this step (build, test, asan-build,
#                  asan-test, docs-check, parity), e.g. after fixing
#                  what stopped the last run
#   -h, --help     this text
#   --license      the licence
#
# Examples:
#   tools/clawt-gate.sh
#   make gate
#   make gate GATE_JOBS=8
#   tools/clawt-gate.sh --from asan-build

set -u
set -o pipefail

readonly -a STEP_NAMES=(build test asan-build asan-test docs-check parity)

gate_jobs=""
from_step=""
gate_dir="build/gate"

declare -a step_times=()

usage () {
	sed -n '/^# Usage:/,/^#   tools\/clawt-gate.sh --from/p' "${0}" | \
		sed 's/^# \{0,1\}//'
}

license () {
	echo 'clawt-gate.sh -- part of clawtilla'
	echo 'SPDX-License-Identifier: AGPL-3.0-or-later'
	echo 'This program is free software: you can redistribute it and/or modify it'
	echo 'under the terms of the GNU Affero General Public License, version 3 or'
	echo '(at your option) any later version.'
}

# The make command line for a step.  Each test step gets the binaries-
# at-once width; each build step gets -j (safe since VENTURE #410).
step_command () {
	local step="${1}"

	case "${step}" in
		build)
			echo "make -j${gate_jobs} clean all"
			;;
		test)
			echo "make -j${gate_jobs} test TEST_JOBS=${gate_jobs}"
			;;
		asan-build)
			echo "make -j${gate_jobs} DEBUG=1 ASAN=1 clean all"
			;;
		asan-test)
			echo "make -j${gate_jobs} DEBUG=1 ASAN=1 test TEST_JOBS=${gate_jobs}"
			;;
		docs-check)
			echo "make docs-check"
			;;
		parity)
			echo "make parity"
			;;
	esac
}

# Print every step's time so far, and the total.
report () {
	local line
	local total=0
	local seconds

	echo
	echo 'Gate timing:'
	for line in "${step_times[@]}"
	do
		seconds="${line##* }"
		total=$((total + seconds))
		printf '  %-12s %4dm%02ds  %s\n' "${line%% *}" \
			$((seconds / 60)) $((seconds % 60)) "${line#* }"
	done
	printf '  %-12s %4dm%02ds\n' 'total' $((total / 60)) $((total % 60))
}

run_step () {
	local step="${1}"
	local command
	local log="${gate_dir}/${step}.log"
	local start
	local rc
	local seconds
	local warnings

	command="$(step_command "${step}")"
	echo "==> gate: ${step}: ${command}"
	start="${SECONDS}"
	# shellcheck disable=SC2086
	${command} 2>&1 | tee "${log}"
	rc=$?
	seconds=$((SECONDS - start))

	# Counted on the log rather than trusted to the exit status: make
	# exits 0 on a warning, and the gate's promise is that there are
	# none.  `grep -c` rather than `grep -q` so pipefail cannot read a
	# SIGPIPE as a match.
	warnings="$(grep -c 'warning:' "${log}" || true)"

	if [[ "${rc}" -ne 0 ]]
	then
		step_times+=("${step} FAILED(exit ${rc}) ${seconds}")
		report
		echo "gate: ${step} failed; its log is ${log}"
		exit 1
	fi
	if [[ "${warnings}" -ne 0 ]]
	then
		step_times+=("${step} FAILED(${warnings} warnings) ${seconds}")
		report
		echo "gate: ${step} printed ${warnings} warning(s); see ${log}:"
		grep -n 'warning:' "${log}" | head -20
		exit 1
	fi
	step_times+=("${step} ok ${seconds}")
	return 0
}

main () {
	local step
	local started=0

	while [[ $# -gt 0 ]]
	do
		# `shift 2` with one word left shifts nothing and fails, so a
		# trailing -j span this loop for ever and ran no step.
		case "${1}" in
			-j|--jobs|--from)
				if [[ $# -lt 2 ]]
				then
					echo "clawt-gate.sh: ${1} takes a value" >&2
					exit 1
				fi
				;;
		esac
		case "${1}" in
			-j|--jobs)
				gate_jobs="${2:-}"
				shift 2
				;;
			--from)
				from_step="${2:-}"
				shift 2
				;;
			-h|--help)
				usage
				exit 0
				;;
			--license)
				license
				exit 0
				;;
			*)
				echo "clawt-gate.sh: unknown argument '${1}'" >&2
				usage >&2
				exit 1
				;;
		esac
	done

	if [[ -z "${gate_jobs}" || "${gate_jobs}" == '0' ]]
	then
		gate_jobs="$(nproc)"
	fi
	case "${gate_jobs}" in
		*[!0-9]*)
			echo "clawt-gate.sh: --jobs takes a number" >&2
			exit 1
			;;
	esac
	if [[ -n "${from_step}" ]] && \
		! printf '%s\n' "${STEP_NAMES[@]}" | grep -qx -- "${from_step}"
	then
		echo "clawt-gate.sh: no step '${from_step}' (${STEP_NAMES[*]})" >&2
		exit 1
	fi
	if [[ ! -f Makefile || ! -f tools/clawt-gate.sh ]]
	then
		echo 'clawt-gate.sh: run it from the top of the clawtilla tree' >&2
		exit 1
	fi

	mkdir -p "${gate_dir}" || exit 1

	for step in "${STEP_NAMES[@]}"
	do
		if [[ -n "${from_step}" && "${started}" -eq 0 && \
			"${step}" != "${from_step}" ]]
		then
			continue
		fi
		started=1
		run_step "${step}"
	done

	report
	echo 'gate: every step passed with zero warnings.'
	exit 0
}

main "$@"
