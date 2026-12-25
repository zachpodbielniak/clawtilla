#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# clawt_secret_ref_resolve() runs a `command:` secret and waits for it: ten
# seconds of a locked password manager, and on the daemon's loop that is
# ten seconds in which nobody is answered.  Seven doors each called it
# there after the rule had been applied to three others (VENTURE #1034),
# so the callers are counted here.  In the daemon, use
# clawt_daemon_secret_ask() or _defer() and then _read(); elsewhere,
# ClawtSecretCache.
#
# Every caller below runs on a worker, but for the cache's own, which is
# for a file or an environment variable.
#
# What this cannot see: a new wait inside a function that calls one of
# these, or a worker's caller moved onto the loop.
set -eu

CDPATH='' cd "$(dirname "$0")/.."

allowed='src/agent/clawt-file-plan.c:2
src/config/clawt-config.c:2
src/config/clawt-secret-cache.c:1
src/core/daemon-grok.c:2
src/mcp/clawt-mcp-tools.c:1'

found="$(grep -rcE --include='*.c' 'clawt_secret_ref_resolve[[:space:]]*\(' src clients plugins \
	| grep -v '^src/config/clawt-secret-ref\.c:' | grep -v ':0$' | LC_ALL=C sort || true)"

if [ "${found}" != "${allowed}" ]
then
	echo 'secret-resolve: the callers that wait for a secret have changed.  Expected:' >&2
	echo "${allowed}" >&2
	echo 'found:' >&2
	echo "${found}" >&2
	echo 'Never wait for one on the main loop; see the head of this file.' >&2
	exit 1
fi

echo 'secret-resolve: OK'
