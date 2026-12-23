#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-gate-args.sh - The release gate refuses an option with no value
#
# `clawt-gate.sh --from test -j` ran for two and a half hours with no
# output: `shift 2` with one word left shifts nothing, so the argument
# loop never ended.  Each value option is given last here, under a
# timeout.  Run from an empty directory, where the gate refuses to start
# even if it accepts the arguments, so no build can begin.

set -eu

CDPATH='' cd "$(dirname "$0")/.."
gate="$(pwd)/tools/clawt-gate.sh"
fixture="$(mktemp -d "${TMPDIR:-/tmp}/clawt-gate-args-XXXXXX")"
trap 'rm -rf -- "${fixture}"' EXIT
cd "${fixture}"

for option in -j --jobs --from
do
	rc=0
	timeout 20 bash "${gate}" "${option}" > out.log 2>&1 || rc=$?
	if [[ "${rc}" -ne 1 ]] || \
		! grep -qF -- "${option} takes a value" out.log
	then
		echo "test-gate-args: '${option}' with no value gave rc=${rc}:" >&2
		cat out.log >&2
		exit 1
	fi
done

echo 'test-gate-args: OK'
