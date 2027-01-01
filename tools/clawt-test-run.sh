#!/usr/bin/env bash
#
# clawt-test-run.sh - Run the hermetic suite, binaries side by side
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# `make test` used to run every test binary one after another in a shell
# loop, into one stream.  Two things were wrong with that (VENTURE #426).
#
# It was slow: about 12 minutes for the release suite and 18 under ASan,
# two-thirds of a 36-minute release gate, on a 20-core machine running
# one core's worth of tests.
#
# And a failure did not say where it was.  Every binary wrote to the same
# terminal, so the 0.87.1 gate needed an awk pass comparing each binary's
# TAP plan with the tests it ran, and then a core dump, to learn which
# binary had died -- the stream said only TESTS FAILED.
#
# So each test now runs on its own, up to --jobs at a time, with its own
# log and its own private TMPDIR, and the run ends with a summary naming
# every test that did not pass and the log that says why.
#
# Not everything can share the machine.  A test case that asserts an
# upper bound on wall-clock time -- "the reply came back before the slow
# write finished" -- measures the machine as well as the code, and twenty
# binaries at once is a loaded machine.  Such a case carries a marker in
# a comment beside it in its tests/test-*.c:
#
#     clawt-test: serial /the/test/path
#
# It is skipped (-s) in the parallel run and run on its own (-p)
# afterwards, alone on the machine, as the whole suite used to be.  A
# marker with no path makes the whole binary serial.  A marked path the
# binary does not list is refused: a renamed test would otherwise slip
# back into the parallel run, and the serial run would run nothing and
# pass.  The marker sits beside the test so it moves with it; a list kept
# here would drift from the suite the way every hand-kept list in this
# tree has.
#
# The two checks a green run has to pass still hold, per test rather
# than per run:
#
#   - clawt-test-litter.sh snapshots each test's private TMPDIR before it
#     starts and checks it after it passes, so litter is charged to the
#     binary that left it.  A failing test is not checked: its
#     directories are the evidence, exactly as before.
#   - clawt-test-children.sh looks for a process the test left running
#     -- still in the process group `timeout` made for it, or carrying
#     its TMPDIR or a HOME under it -- and fails a passing test that left
#     one (LEAK).  It kills what it finds whatever the verdict, so an
#     orphan cannot outlive the run that made it (VENTURE #599).
#   - clawt-test-floor.sh is handed the number of binaries that ran.
#
# A test that runs past --timeout is killed and reported TIMEOUT: a test
# that can hang is worse than one that fails, and in a parallel run it
# would also hold every other result hostage.
#
# The longest tests start first, so the run is not left waiting on one
# that happened to start last.  Each run's times are kept in
# build/test-times/, outside the build type's own tree so that the
# gate's `clean` does not throw them away; with none recorded yet, the
# size of a test's source stands in.
#
# Usage: clawt-test-run.sh [options] <test-binary>...
#
#   -j, --jobs N        tests run at once (default: nproc)
#   -t, --timeout SEC   per test (default: 1800)
#   -l, --log-dir DIR   where the logs go (default: <build>/test-logs)
#   -b, --build-dir DIR the build tree, CLAWT_BUILD_DIR for the shell
#                       tests (required)
#   -p, --pod-modules D CLAWT_POD_MODULE_DIR for the shell tests only
#   -h, --help          this text
#   --license           the licence
#
# CLAWT_TEST_RUN_ROOT is where the run's directory is made (default
# /tmp, never $TMPDIR: a long TMPDIR would push the suite's sockets past
# sun_path's 108 bytes).  tests/test-test-run.sh points it at its own.
# LSAN_OPTIONS is inherited from the caller.  The pod module directory
# reaches the shell tests only, as it always has: test-daemon sets and
# unsets CLAWT_POD_MODULE_DIR itself to test the lookup without it.

set -u
set -o pipefail

readonly SERIAL_MARKER='clawt-test: serial'

jobs=""
timeout_seconds=1800
log_dir=""
build_dir=""
pod_module_dir=""
run_dir=""
times_file=""

# What a test is: "kind|path|log name|extra arguments".  kind is binary,
# shell or serial (the serial cases of a binary, run alone).
declare -a parallel_set=()
declare -a serial_set=()
declare -a all_names=()
declare -A skip_args=()
declare -A only_args=()
declare -A whole_serial=()

usage () {
	sed -n '/^# Usage:/,/^#   --license/p' "${0}" | sed 's/^# \{0,1\}//'
	echo
	echo 'Examples:'
	echo '  tools/clawt-test-run.sh -b build/release build/release/tests/test-*'
	echo '  tools/clawt-test-run.sh -j 4 -b build/debug build/debug/tests/test-ipc'
	echo '  make test TEST_JOBS=8'
}

license () {
	echo 'clawt-test-run.sh -- part of clawtilla'
	echo 'SPDX-License-Identifier: AGPL-3.0-or-later'
	echo 'This program is free software: you can redistribute it and/or modify it'
	echo 'under the terms of the GNU Affero General Public License, version 3 or'
	echo '(at your option) any later version.'
}

# The run's own directory, gone, when nothing in it is evidence: every
# passing test's directory was removed as it passed (a littering one is
# LITTER, not a pass), so what is left is the run's own furniture -- the
# listing directory and HOME.
#
# HOME is a path that did not exist, but it does not stay that way:
# crispy compiles podomation's scripts into ~/.cache/crispy, ccache
# keeps ~/.cache/ccache, and something makes ~/.local/state.  The old
# `rmdir no-home` could never remove that, so every green run left a
# /tmp/clawt-run-*/no-home behind -- hundreds of them.  Removed by its
# known path under the mktemp directory, never through $HOME, and only
# here, so a failing run keeps it beside its other evidence.
#
# Returns non-zero when the directory still holds something else.
remove_run_dir () {
	[[ -n "${run_dir}" && -d "${run_dir}" ]] || return 0
	case "${run_dir}" in
		*/clawt-run-??????)
			;;
		*)
			echo "clawt-test-run.sh: not removing ${run_dir}: not a run directory" >&2
			return 1
			;;
	esac
	rm -rf -- "${run_dir}/no-home" "${run_dir}/list"
	rmdir -- "${run_dir}" 2> /dev/null
}

# Read a binary's serial markers into whole_serial, skip_args and
# only_args.  Returns non-zero when a marked path is not one of the
# binary's tests.
read_markers () {
	local path="${1}"
	local name
	local source
	local marked
	local listed
	local case_path
	local rc=0

	name="$(basename "${path}")"
	source="tests/${name}.c"
	[[ -f "${source}" ]] || return 0
	if ! grep -q "${SERIAL_MARKER}" "${source}"
	then
		return 0
	fi

	# A marker followed by nothing, a comment's end or `--` is the
	# whole binary.
	if grep -q "${SERIAL_MARKER} *\(\*/\|--\|$\)" "${source}"
	then
		whole_serial["${name}"]=1
		return 0
	fi

	# Otherwise each marker names one test path.
	marked="$(sed -n "s|.*${SERIAL_MARKER} *\(/[^ *]*\).*|\1|p" "${source}" | sort -u)"
	# Listed under a directory of its own, removed with the run: a
	# binary whose main() makes its fixtures before g_test_run() leaves
	# them behind when -l returns early, and they used to land loose in
	# the run's directory, which then outlived every green run.
	mkdir -p "${run_dir}/list"
	listed="$(TMPDIR="${run_dir}/list" "${path}" -l 2> /dev/null | sed -n 's|^# \(/.*\)|\1|p')"
	while IFS= read -r case_path
	do
		[[ -n "${case_path}" ]] || continue
		if ! grep -qxF -- "${case_path}" <<< "${listed}"
		then
			echo "clawt-test-run.sh: ${source} marks ${case_path} serial, and ${name} has no such test" >&2
			rc=1
			continue
		fi
		skip_args["${name}"]+=" -s ${case_path}"
		only_args["${name}"]+=" -p ${case_path}"
	done <<< "${marked}"

	return "${rc}"
}

# How long a test took last time, in tenths of a second, or a stand-in.
# Unknown tests sort as if long, so a new test is not left until last.
weight () {
	local log_name="${1}"
	local source="${2}"
	local seconds=""

	if [[ -f "${times_file}" ]]
	then
		seconds="$(awk -v n="${log_name}" '$2 == n { print $1; exit }' "${times_file}")"
	fi
	if [[ -n "${seconds}" ]]
	then
		awk -v s="${seconds}" 'BEGIN { printf "%d\n", s * 10 }'
	elif [[ -f "${source}" ]]
	then
		# A byte of source is very roughly a hundredth of a second
		# of test: wrong by a lot, and mostly in the right order.
		echo $(( $(wc -c < "${source}") / 1000 ))
	else
		echo 1000000
	fi
}

# The shell a test script asks for on its first line: bash or sh.
interpreter () {
	local first

	IFS= read -r first < "${1}" || true
	if [[ "${first}" == *bash* ]]
	then
		echo 'bash'
	else
		echo 'sh'
	fi
}

# The process check, from the root like the litter check.
sh_children () {
	bash tools/clawt-test-children.sh "$@"
}

# Run one test into its own log, and record a one-line verdict beside it.
# The verdict file is what the summary reads, so a test whose runner died
# before writing one is still found: it has a log and no verdict.
run_one () {
	local spec="${1}"
	local index="${2}"
	local kind
	local path
	local log_name
	local extra
	local tmp
	local log
	local verdict_file
	local start
	local end
	local rc
	local verdict
	local group=0
	local -a extra_args=()

	IFS='|' read -r kind path log_name extra <<< "${spec}"
	read -r -a extra_args <<< "${extra}"
	log="${log_dir}/${log_name}.log"
	verdict_file="${log_dir}/${log_name}.verdict"

	# Short on purpose: a socket under TMPDIR has 108 bytes of sun_path,
	# and a binary's name would spend thirty of them.
	tmp="${run_dir}/${index}"
	mkdir -p "${tmp}"

	start="${EPOCHREALTIME}"
	{
		echo "# ${log_name}: TMPDIR=${tmp}${extra}"
		TMPDIR="${tmp}" sh tools/clawt-test-litter.sh snapshot \
			"${log_dir}/${log_name}.litter"
		if [[ "${kind}" == 'shell' ]]
		then
			# By the interpreter its first line names: most are
			# POSIX sh and were always run as `sh`.
			TMPDIR="${tmp}" CLAWT_BUILD_DIR="${build_dir}" \
				CLAWT_POD_MODULE_DIR="${pod_module_dir}" \
				timeout --kill-after=30 "${timeout_seconds}" \
				"$(interpreter "${path}")" "${path}" &
		else
			TMPDIR="${tmp}" timeout --kill-after=30 \
				"${timeout_seconds}" "${path}" "${extra_args[@]}" &
		fi
		# Started in the background only to learn its pid: timeout
		# makes a process group of that number, and everything the
		# test starts is in it unless it leaves.
		group=$!
		wait "${group}"
	} > "${log}" 2>&1 < /dev/null
	rc=$?
	end="${EPOCHREALTIME}"

	case "${rc}" in
		0)
			verdict='PASS'
			if ! TMPDIR="${tmp}" sh tools/clawt-test-litter.sh check \
				"${log_dir}/${log_name}.litter" >> "${log}" 2>&1
			then
				verdict='LITTER'
			fi
			;;
		77)
			verdict='SKIP'
			;;
		124|137)
			verdict='TIMEOUT'
			;;
		*)
			if [[ "${rc}" -gt 128 ]]
			then
				verdict="CRASH(signal-$((rc - 128)))"
			else
				verdict="FAIL(exit-${rc})"
			fi
			;;
	esac

	# And no process left behind (clawt-test-children.sh), whatever the
	# verdict: one left by a failing test is killed too, so it cannot be
	# charged to the next run, but only a passing test is failed for it.
	# Run without the test's TMPDIR, which is part of what it looks for.
	if ! sh_children check "${tmp}" "${group}" >> "${log}" 2>&1 &&
		[[ "${verdict}" == 'PASS' ]]
	then
		verdict='LEAK'
	fi

	# Nothing to keep from a clean directory; a dirty one is evidence.
	if [[ "${verdict}" == 'PASS' || "${verdict}" == 'SKIP' ]]
	then
		rmdir "${tmp}" 2> /dev/null || true
	fi

	printf '%s %s %s\n' "${verdict}" \
		"$(awk -v a="${start}" -v b="${end}" 'BEGIN { printf "%.1f", b - a }')" \
		"${kind}" > "${verdict_file}"
	printf '  --> %-50s %-18s %6ss\n' "${log_name}" "${verdict}" \
		"$(cut -d' ' -f2 "${verdict_file}")"
	return 0
}

# Run a list of tests, at most N at a time.  `wait -n` returns when any
# one job ends, so a slow test holds one slot and not the whole pool.
run_pool () {
	local width="${1}"
	local offset="${2}"
	local i=0
	local spec

	shift 2
	for spec in "$@"
	do
		while [[ "$(jobs -rp | wc -l)" -ge "${width}" ]]
		do
			wait -n
		done
		run_one "${spec}" "$((offset + i))" &
		i=$((i + 1))
	done
	wait
}

# Order a list of specs longest first.
by_weight () {
	local spec
	local kind
	local path
	local log_name
	local extra
	local source

	for spec in "$@"
	do
		IFS='|' read -r kind path log_name extra <<< "${spec}"
		if [[ "${kind}" == 'shell' ]]
		then
			source="${path}"
		else
			source="tests/$(basename "${path}").c"
		fi
		printf '%s\t%s\n' "$(weight "${log_name}" "${source}")" "${spec}"
	done | sort -t "$(printf '\t')" -k1,1 -rn | cut -f2-
}

# What was skipped, and why: every `# SKIP` a binary said and every shell
# test that exited 77, under its reason (VENTURE #1133).  A case left to
# the serial run ("by request") is not one.  Without this a machine that
# cannot run a part of the suite reads like one that did.
list_skips () {
	local log_name
	local verdict

	for log_name in "${all_names[@]}"
	do
		[[ -f "${log_dir}/${log_name}.verdict" ]] || continue
		read -r verdict _ < "${log_dir}/${log_name}.verdict"
		if [[ "${verdict}" == 'SKIP' ]]
		then
			printf '%s\t%s\n' \
				"$(grep -av '^#' "${log_dir}/${log_name}.log" | tail -n 1 | cut -c1-200)" \
				"${log_name}"
			continue
		fi
		sed -nE 's|^ok [0-9]+ (/[^ ]*) # SKIP ?(.*)$|\2\t\1|p' \
			"${log_dir}/${log_name}.log" |
			grep -av '^by request'
	done | sort | awk -F '\t' '
		{
			reason = $1 == "" ? "no reason given" : $1
			if (!(reason in cases))
				order[++reasons] = reason
			cases[reason] = cases[reason] "        " $2 "\n"
			count[reason]++
			total++
		}
		END {
			if (total == 0)
				exit
			printf "  skipped, and why (%d):\n", total
			for (i = 1; i <= reasons; i++)
				printf "    %s (%d)\n%s", order[i],
					count[order[i]], cases[order[i]]
		}'
}

# Read every verdict and print the summary.  Returns non-zero when any
# test did not pass.  Writes the number of binaries that ran to
# <log-dir>/ran for the floor, and this run's times for the next one.
summarise () {
	local log_name
	local line
	local verdict
	local seconds
	local kind
	local passed=0
	local skipped=0
	local ran=0
	local -a failed=()
	local -a timings=()

	for log_name in "${all_names[@]}"
	do
		if [[ ! -f "${log_dir}/${log_name}.verdict" ]]
		then
			failed+=("${log_name} NO-VERDICT ${log_dir}/${log_name}.log")
			continue
		fi
		read -r verdict seconds kind < "${log_dir}/${log_name}.verdict"
		if [[ "${kind}" == 'binary' ]]
		then
			ran=$((ran + 1))
		fi
		timings+=("${seconds} ${log_name}")
		case "${verdict}" in
			PASS)
				passed=$((passed + 1))
				;;
			SKIP)
				skipped=$((skipped + 1))
				;;
			*)
				failed+=("${log_name} ${verdict} ${log_dir}/${log_name}.log")
				;;
		esac
	done

	if [[ "${#timings[@]}" -gt 0 ]]
	then
		mkdir -p "$(dirname "${times_file}")" && \
			printf '%s\n' "${timings[@]}" > "${times_file}"
	fi

	echo
	echo "Test summary: ${passed} passed, ${skipped} skipped, ${#failed[@]} failed (logs: ${log_dir})"
	echo '  slowest:'
	printf '%s\n' "${timings[@]}" | sort -rn | sed -n '1,5p' | \
		awk '{ printf "    %-50s %6ss\n", $2, $1 }'
	list_skips
	if [[ "${#failed[@]}" -gt 0 ]]
	then
		echo '  did not pass:'
		for line in "${failed[@]}"
		do
			# shellcheck disable=SC2086
			printf '    %-50s %-18s %s\n' ${line}
			# The first line that says what went wrong, when the
			# log has one: a GTest `not ok`, an assertion, a
			# sanitizer report or litter.
			grep -a -m 1 -E '^not ok|ERROR|Sanitizer|^test-litter:|^test-children:' \
				"${line##* }" 2> /dev/null | cut -c1-200 | \
				sed 's/^/        /'
		done
	fi
	echo "${ran}" > "${log_dir}/ran"

	[[ "${#failed[@]}" -eq 0 ]]
}

main () {
	local path
	local name
	local rc=0
	local started
	local -a ordered=()

	while [[ $# -gt 0 ]]
	do
		# `shift 2` with one word left shifts nothing and fails, so an
		# option that came last without its value span this loop for
		# ever (VENTURE #1002).
		case "${1}" in
			-j|--jobs|-t|--timeout|-l|--log-dir|-b|--build-dir|-p|--pod-modules)
				if [[ $# -lt 2 ]]
				then
					echo "clawt-test-run.sh: ${1} takes a value" >&2
					exit 1
				fi
				;;
		esac
		case "${1}" in
			-j|--jobs)
				jobs="${2:-}"
				shift 2
				;;
			-t|--timeout)
				timeout_seconds="${2:-}"
				shift 2
				;;
			-l|--log-dir)
				log_dir="${2:-}"
				shift 2
				;;
			-b|--build-dir)
				build_dir="${2:-}"
				shift 2
				;;
			-p|--pod-modules)
				pod_module_dir="${2:-}"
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
			--)
				shift
				break
				;;
			-*)
				echo "clawt-test-run.sh: unknown option '${1}'" >&2
				usage >&2
				exit 1
				;;
			*)
				break
				;;
		esac
	done

	if [[ -z "${build_dir}" || $# -eq 0 ]]
	then
		echo 'clawt-test-run.sh requires --build-dir and at least one test binary' >&2
		echo 'clawt-test-run.sh -b <build-dir> <test-binary>...' >&2
		exit 1
	fi
	if [[ -z "${jobs}" || "${jobs}" == '0' ]]
	then
		jobs="$(nproc)"
	fi
	case "${jobs}${timeout_seconds}" in
		*[!0-9]*)
			echo "clawt-test-run.sh: --jobs and --timeout take a number" >&2
			exit 1
			;;
	esac
	if [[ -z "${log_dir}" ]]
	then
		log_dir="${build_dir}/test-logs"
	fi
	times_file="$(dirname "${build_dir}")/test-times/$(basename "${build_dir}").times"

	# The logs belong to this run only: a verdict left by the last one
	# would be read as this one's.
	rm -rf "${log_dir}"
	mkdir -p "${log_dir}" || exit 1

	# One private TMPDIR for the run, one directory per test under it.
	# HOME is a path that does not exist, so a default naming the home
	# directory reads nothing -- see AGENTS.md, "In tests".
	run_dir="$(mktemp -d "${CLAWT_TEST_RUN_ROOT:-/tmp}/clawt-run-XXXXXX")" || exit 1
	HOME="${run_dir}/no-home"
	export HOME

	# GIO's file operations go to the desktop's gvfs daemon unless told
	# otherwise, so a wedged gvfs on the machine timed out
	# /disk/make-and-trash-stay-inside ("Timeout was reached") on every
	# run.  The suite must not need anything the desktop runs.
	GIO_USE_VFS=local
	export GIO_USE_VFS

	for path in "$@"
	do
		[[ -x "${path}" ]] || continue
		name="$(basename "${path}")"
		read_markers "${path}" || rc=1
		all_names+=("${name}")
		if [[ -n "${whole_serial[${name}]:-}" ]]
		then
			serial_set+=("binary|${path}|${name}|")
			continue
		fi
		parallel_set+=("binary|${path}|${name}|${skip_args[${name}]:-}")
		if [[ -n "${only_args[${name}]:-}" ]]
		then
			all_names+=("${name}.serial")
			serial_set+=("serial|${path}|${name}.serial|${only_args[${name}]}")
		fi
	done
	if [[ "${rc}" -ne 0 ]]
	then
		echo 'TESTS FAILED: a serial marker names no test'
		remove_run_dir
		exit 1
	fi

	# The shell tests are greps, and builds of little trees of their own,
	# and indifferent to load, so they share the pool.
	for path in tests/test-*.sh
	do
		[[ -f "${path}" ]] || continue
		name="$(basename "${path}")"
		all_names+=("${name}")
		parallel_set+=("shell|${path}|${name}|")
	done

	mapfile -t ordered < <(by_weight "${parallel_set[@]}")
	started="${SECONDS}"
	echo "Running ${#ordered[@]} tests, ${jobs} at a time (TMPDIR ${run_dir}, logs ${log_dir})..."
	run_pool "${jobs}" 0 "${ordered[@]}"
	echo "  ... $((SECONDS - started))s"

	if [[ "${#serial_set[@]}" -gt 0 ]]
	then
		started="${SECONDS}"
		echo "Running ${#serial_set[@]} timing-sensitive tests one at a time..."
		run_pool 1 1000 "${serial_set[@]}"
		echo "  ... $((SECONDS - started))s"
	fi

	if ! summarise
	then
		echo "TESTS FAILED"
		exit 1
	fi

	sh tools/clawt-test-floor.sh "$(cat "${log_dir}/ran")" || exit 1

	if ! remove_run_dir
	then
		echo "TESTS FAILED: the run's directory ${run_dir} still holds:"
		find "${run_dir}" -mindepth 1 -maxdepth 2 | sed 's/^/        /'
		exit 1
	fi
	echo "All tests passed."
	exit 0
}

main "$@"
