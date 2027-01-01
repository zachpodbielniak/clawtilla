#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-test-run.sh - The parallel runner names what failed, and how
#
# tools/clawt-test-run.sh is what `make test` runs (VENTURE #426).  Its
# whole reason to exist is that a failure says which binary and where
# its log is, so that is checked against fake binaries in a tree of
# their own: one that passes, one that fails, one that crashes, one that
# hangs past the timeout, one that passes and leaves a temporary
# directory behind, and one that passes and leaves a process running.  Then the serial markers: a marked case is skipped
# in the parallel run and run alone afterwards, and a marker naming a
# test the binary does not have is refused before anything runs.
#
# Each fake is a shell script standing in for a GTest binary; its
# tests/<name>.c holds only what the runner and the litter check read
# from a source -- markers and g_dir_make_tmp() templates.

set -eu

CDPATH='' cd "$(dirname "$0")/.."
root="$(pwd)"
fixture="$(mktemp -d "${TMPDIR:-/tmp}/clawt-test-run-XXXXXX")"

cleanup () {
	rm -rf -- "${fixture}"
}
trap cleanup EXIT

fail () {
	echo "test-test-run: ${1}" >&2
	if [[ -f "${fixture}/out.log" ]]
	then
		sed 's/^/  | /' "${fixture}/out.log" >&2
	fi
	exit 1
}

mkdir -p "${fixture}/tools" "${fixture}/tests" "${fixture}/build/fake/tests" \
	"${fixture}/runs"
cp "${root}/tools/clawt-test-run.sh" "${root}/tools/clawt-test-litter.sh" \
	"${root}/tools/clawt-test-floor.sh" "${root}/tools/clawt-test-children.sh" \
	"${fixture}/tools/"
bin="${fixture}/build/fake/tests"
export CLAWT_TEST_RUN_ROOT="${fixture}/runs"

# fake <name> <body>: an executable test and an empty source for it.
fake () {
	printf '#!/bin/sh\n%s\n' "${2}" > "${bin}/${1}"
	chmod +x "${bin}/${1}"
	: > "${fixture}/tests/${1}.c"
}

fake test-good 'exit 0'
fake test-bad 'echo "not ok 1 /bad/case"; exit 1'
fake test-crash 'kill -SEGV $$'
fake test-hang 'exec sleep 60'
# shellcheck disable=SC2016 # expanded by the fake, not here
fake test-litter 'mkdir "${TMPDIR}/clawt-fake-litter-abc123"; exit 0'
printf '%s\n' 'g_dir_make_tmp("clawt-fake-litter-XXXXXX", NULL);' \
	> "${fixture}/tests/test-litter.c"
# Exits with a child still running, as a fake agent's shell did when its
# backgrounded sleep outlived it (VENTURE #599).  The pid is written so
# this test can say whether the runner ended it.
# shellcheck disable=SC2016 # expanded by the fake, not here
fake test-orphan 'sleep 120 & echo "$!" > "${0}.pid"; exit 0'

cd "${fixture}"

# ── Every way to fail, each named with its log ─────────────────────────

if bash tools/clawt-test-run.sh -j 4 -t 3 -b build/fake \
	"${bin}/test-good" "${bin}/test-bad" "${bin}/test-crash" \
	"${bin}/test-hang" "${bin}/test-litter" "${bin}/test-orphan" \
	> out.log 2>&1
then
	fail 'a run with five failures passed'
fi

logs="build/fake/test-logs"
grep -qE "test-bad +FAIL\(exit-1\) +${logs}/test-bad.log" out.log ||
	fail 'the failing binary is not named with its log'
grep -qE "test-crash +CRASH\(signal-11\) +${logs}/test-crash.log" out.log ||
	fail 'the crashing binary is not named as a crash'
grep -qE "test-hang +TIMEOUT +${logs}/test-hang.log" out.log ||
	fail 'the hanging binary is not named as a timeout'
grep -qE "test-litter +LITTER +${logs}/test-litter.log" out.log ||
	fail 'the littering binary is not named'
grep -q 'clawt-fake-litter-abc123' "${logs}/test-litter.log" ||
	fail 'the litter log does not name the directory left behind'
grep -qE "test-orphan +LEAK +${logs}/test-orphan.log" out.log ||
	fail 'the binary that left a process running is not named'
grep -q 'pid [0-9]*: sleep 120' "${logs}/test-orphan.log" ||
	fail 'the leak log does not name the process left behind'
orphan="$(cat "${bin}/test-orphan.pid")"
if [[ -n "${orphan}" ]] && kill -0 "${orphan}" 2> /dev/null &&
	[[ "$(tr '\0' ' ' < "/proc/${orphan}/cmdline")" == 'sleep 120 ' ]]
then
	kill "${orphan}"
	fail 'the process the test left behind was not ended'
fi
grep -qE 'did not pass:' out.log || fail 'no failure list'
sed -n '/did not pass:/,$p' out.log > failed.log
if grep -q 'test-good' failed.log
then
	fail 'the passing binary is listed as a failure'
fi
grep -q '^not ok 1 /bad/case' "${logs}/test-bad.log" ||
	fail "the failing binary's own output is not in its log"
grep -qx '        not ok 1 /bad/case' out.log ||
	fail 'the summary does not quote what failed'
grep -q '        test-litter: the suite passed but left' out.log ||
	fail 'the summary does not say why litter failed'
grep -q '1 passed, 0 skipped, 5 failed' out.log ||
	fail 'the counts are wrong'

# ── What was skipped is listed with its reason (#1133) ─────────────────

fake test-partly 'echo "ok 1 /partly/runs"
echo "ok 2 /partly/needs-a # SKIP no cgroup here"
echo "ok 3 /partly/needs-b # SKIP no cgroup here"
echo "ok 4 /partly/alone # SKIP by request (-s option)"'
fake test-skips 'echo "needs a browser"; exit 77'
bash tools/clawt-test-run.sh -b build/fake "${bin}/test-good" \
	"${bin}/test-partly" "${bin}/test-skips" > out.log 2>&1 || true
sed -n '/skipped, and why/,$p' out.log > skipped.log
printf '%s\n' '  skipped, and why (3):' '    needs a browser (1)' \
	'        test-skips' '    no cgroup here (2)' \
	'        /partly/needs-a' '        /partly/needs-b' > wanted.log
head -n 6 skipped.log | diff wanted.log - ||
	fail 'the summary does not list what was skipped, and why'
if grep -q '/partly/alone\|/partly/runs' skipped.log
then
	fail 'a case that is not skipped is listed as one'
fi
bash tools/clawt-test-run.sh -b build/fake "${bin}/test-good" > out.log 2>&1 || true
if grep -q 'skipped, and why' out.log
then
	fail 'a run that skipped nothing says it did'
fi

# ── An option without its value is refused, not looped on (#1002) ──────

for option in -j --jobs -t --timeout -l --log-dir -b --build-dir -p --pod-modules
do
	if timeout 10 bash tools/clawt-test-run.sh "${option}" > out.log 2>&1
	then
		fail "${option} without a value was accepted"
	fi
	grep -qF -- "${option} takes a value" out.log ||
		fail "${option} without a value was not refused by name"
done

# ── A green run still has to clear the floor ──────────────────────────

if bash tools/clawt-test-run.sh -b build/fake "${bin}/test-good" > out.log 2>&1
then
	fail 'one binary cleared a floor of over a hundred'
fi
grep -q 'test-floor: only 1 test binaries ran' out.log ||
	fail 'the floor was not what refused the run'

# ── A serial case: skipped in the pool, run alone after ───────────────

cat > "${bin}/test-timed" << 'EOF'
#!/bin/sh
# Lists two cases for -l; otherwise records how it was asked to run.
if [ "${1:-}" = "-l" ]
then
	printf '# /timed/fast\n# /timed/wall-clock\n'
	exit 0
fi
echo "$*" >> "${0}.calls"
exit 0
EOF
chmod +x "${bin}/test-timed"
printf '%s\n' '/*' ' * clawt-test: serial /timed/wall-clock' ' */' \
	> "${fixture}/tests/test-timed.c"

bash tools/clawt-test-run.sh -b build/fake "${bin}/test-timed" > out.log 2>&1 || true
grep -qxF -- '-s /timed/wall-clock' "${bin}/test-timed.calls" ||
	fail 'the serial case was not skipped in the parallel run'
grep -qxF -- '-p /timed/wall-clock' "${bin}/test-timed.calls" ||
	fail 'the serial case was not run on its own'
[[ "$(wc -l < "${bin}/test-timed.calls")" -eq 2 ]] ||
	fail 'the binary was not run exactly twice'
grep -q 'Running 1 timing-sensitive tests one at a time' out.log ||
	fail 'the serial run did not happen'

# ── A marker naming no test is refused before anything runs ──────────

rm -f "${bin}/test-timed.calls"
printf '%s\n' '/* clawt-test: serial /timed/renamed-away */' \
	> "${fixture}/tests/test-timed.c"
if bash tools/clawt-test-run.sh -b build/fake "${bin}/test-timed" > out.log 2>&1
then
	fail 'a marker naming no test was accepted'
fi
grep -q 'marks /timed/renamed-away serial, and test-timed has no such test' out.log ||
	fail 'the stale marker was not named'
[[ ! -e "${bin}/test-timed.calls" ]] ||
	fail 'a test ran before the stale marker was refused'

# ── A green run leaves nothing; a failing one keeps its evidence ──────
#
# HOME is a path that does not exist when the run starts, but crispy and
# ccache write under it, so the run's directory outlived every green run
# as clawt-run-*/no-home.  And a binary listed for its markers (-l) may
# leave the fixtures its main() made before g_test_run().  The floor is
# stubbed here: it is checked above, and a green run of three fakes is
# what this part needs.

printf '#!/bin/sh\nexit 0\n' > tools/clawt-test-floor.sh
# shellcheck disable=SC2016 # expanded by the fake, not here
fake test-home 'mkdir -p "${HOME}/.cache/crispy" && : > "${HOME}/.cache/crispy/x.so"; exit 0'
cat > "${bin}/test-listed" << 'EOF'
#!/bin/sh
# Leaves a directory when listed, as a main() that makes fixtures does.
if [ "${1:-}" = "-l" ]
then
	mkdir "${TMPDIR}/clawt-fixture-made-early"
	printf '# /listed/wall-clock\n'
	exit 0
fi
exit 0
EOF
chmod +x "${bin}/test-listed"
printf '%s\n' '/* clawt-test: serial /listed/wall-clock */' \
	> "${fixture}/tests/test-listed.c"

clear_runs () {
	find runs -mindepth 1 -maxdepth 1 -exec rm -rf -- {} +
}

clear_runs
bash tools/clawt-test-run.sh -b build/fake "${bin}/test-good" \
	"${bin}/test-home" "${bin}/test-listed" > out.log 2>&1 ||
	fail 'a run of three passing binaries failed'
grep -q 'All tests passed.' out.log || fail 'the green run did not say so'
left="$(find runs -mindepth 1 | head -n 5)"
[[ -z "${left}" ]] || fail "a green run left ${left}"

clear_runs
if bash tools/clawt-test-run.sh -b build/fake "${bin}/test-bad" \
	"${bin}/test-home" > out.log 2>&1
then
	fail 'a run with a failure passed'
fi
compgen -G 'runs/clawt-run-*/no-home/.cache/crispy/x.so' > /dev/null ||
	fail 'a failing run did not keep its HOME'

echo 'test-test-run: OK'
