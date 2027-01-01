#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-test-deps-check.sh - `make test` names a missing GStreamer element
#
# tools/clawt-test-deps-check.sh, with a fake gst-inspect, so that what
# this machine has does not matter: every key has a row in the table of
# packages, a missing element is named with its Fedora package and alone,
# a complete machine hears nothing, and `make test` runs the check.

set -euo pipefail

CDPATH='' cd "$(dirname "$0")/.."
check="tools/clawt-test-deps-check.sh"
work="$(mktemp -d "${TMPDIR:-/tmp}/clawt-test-deps-XXXXXX")"

cleanup () {
	rm -rf -- "${work}"
}
trap cleanup EXIT

fail () {
	echo "test-test-deps-check: FAIL: $*" >&2
	exit 1
}

while IFS= read -r key
do
	bash tools/clawt-install-deps.sh --package "${key}" --distro fedora \
		> /dev/null 2>&1 ||
		fail "'${key}' has no row in clawt-install-deps.sh"
done < <(bash "${check}" --keys)
[[ -n "$(bash "${check}" --keys)" ]] || fail 'it checks nothing'

printf '#!/bin/sh\nexit 0\n' > "${work}/all"
# shellcheck disable=SC2016 # $2 is the fake's own
printf '#!/bin/sh\n[ "$2" != jpegenc ]\n' > "${work}/no-jpeg"
chmod +x "${work}/all" "${work}/no-jpeg"

GST_INSPECT="${work}/all" bash "${check}" > "${work}/out" 2>&1 ||
	fail "a complete machine was refused: $(cat "${work}/out")"
[[ ! -s "${work}/out" ]] || fail "a complete machine was told $(cat "${work}/out")"

if GST_INSPECT="${work}/no-jpeg" bash "${check}" > "${work}/out" 2>&1
then
	fail 'a machine with no jpegenc passed'
fi
grep -q 'jpegenc -- Fedora: gstreamer1-plugins-good' "${work}/out" ||
	fail "the package is not named: $(cat "${work}/out")"
if grep -q 'pngenc' "${work}/out"
then
	fail 'an element that is there was named'
fi

if GST_INSPECT="${work}/nothing" bash "${check}" > "${work}/out" 2>&1
then
	fail 'a machine with no gst-inspect passed'
fi
grep -q 'Fedora: gstreamer1' "${work}/out" || fail 'gst-inspect has no package'

grep -q '^test: test-deps-check ' Makefile ||
	fail 'make test does not run the check'

echo 'test-test-deps-check: OK'
