#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Every test that starts a daemon runs with a home of its own: a daemon
# reads ~/.agents/skills (skills.extra_dirs) and more under $HOME, so a
# test run with the operator's home passes or fails on their files.
set -eu

CDPATH='' cd "$(dirname "$0")/.."

missing=$(grep -l 'clawt_daemon_new' tests/*.c |
	xargs grep -LE 'clawt_test_init\(|G_TEST_OPTION_ISOLATE_DIRS' || true)

if [ -n "${missing}" ]; then
	echo "daemon tests that start without clawt_test_init():"
	echo "${missing}"
	exit 1
fi

echo "daemon tests have a home of their own: OK"
