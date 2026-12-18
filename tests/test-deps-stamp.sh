#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-deps-stamp.sh - A moved dependency pin rebuilds the dep archives
#
# libreclaw builds each bundled dep's archive with a rule that has no
# prerequisites, so after the pin moved to libreclaw v0.39.3 (htmx-glib
# v1.0.1) `make clean all` linked the v1.0.0 archive still on disk and
# two web tests failed.  `make deps` now records the commit of
# deps/libreclaw and of every submodule under it
# (tools/clawt-deps-stamp.sh) and cleans every dep when that changes.
#
# Checked against a little tree of its own -- a repository with a
# submodule that has a submodule -- rather than the real one, which a
# test must not move:
#
#   - a record written after a build matches what is checked out;
#   - a submodule two levels down moving to another commit is a mismatch
#     that names it;
#   - no record at all is a mismatch, never a match;
#   - a tree with no git metadata has nothing to compare and is let be;
#   - and the Makefile's deps recipe checks before it builds and records
#     after, so the script is wired to the thing it guards.

set -eu

CDPATH='' cd "$(dirname "$0")/.."
root="$(pwd)"
work="$(mktemp -d "${TMPDIR:-/tmp}/clawt-deps-stamp-XXXXXX")"

cleanup () {
	rm -rf -- "${work}"
}
trap cleanup EXIT

fail () {
	echo "test-deps-stamp: ${1}" >&2
	if [[ -f "${work}/out.log" ]]
	then
		sed 's/^/  | /' "${work}/out.log" >&2
	fi
	exit 1
}

# No operator configuration, and an identity of the test's own: HOME is
# a path that does not exist under `make test`.
export GIT_CONFIG_NOSYSTEM=1
export GIT_CONFIG_GLOBAL=/dev/null
export GIT_AUTHOR_NAME=test GIT_AUTHOR_EMAIL=test@example.invalid
export GIT_COMMITTER_NAME=test GIT_COMMITTER_EMAIL=test@example.invalid

stamp="${root}/tools/clawt-deps-stamp.sh"

# repo <dir>: a repository with one commit.
repo () {
	mkdir -p "${1}"
	git -C "${1}" init -q -b master
	echo one > "${1}/file"
	git -C "${1}" add file
	git -C "${1}" commit -q -m one
}

# A leaf, a middle that holds it, and a top that holds the middle: the
# shape of libreclaw -> podomation -> crispy.
repo "${work}/src/leaf"
repo "${work}/src/middle"
git -C "${work}/src/middle" -c protocol.file.allow=always \
	submodule add -q "${work}/src/leaf" deps/leaf
git -C "${work}/src/middle" commit -q -m 'add leaf'
repo "${work}/top"
git -C "${work}/top" -c protocol.file.allow=always \
	submodule add -q "${work}/src/middle" deps/middle
git -C "${work}/top" -c protocol.file.allow=always \
	submodule update -q --init --recursive
git -C "${work}/top" commit -q -m 'add middle'

record="${work}/build/deps.stamp"

# ── No record is not a match ──────────────────────────────────────────

if bash "${stamp}" check "${work}/top" "${record}" > "${work}/out.log" 2>&1
then
	fail 'a missing record was read as a match'
fi
grep -q 'no record' "${work}/out.log" || fail 'a missing record was not named'

# ── Recorded, then matching ───────────────────────────────────────────

bash "${stamp}" state "${work}/top" > "${work}/state"
[[ "$(wc -l < "${work}/state")" -eq 3 ]] ||
	fail "the state is not the tree and both submodules: $(cat "${work}/state")"
grep -q ' deps/middle/deps/leaf$' "${work}/state" ||
	fail 'the nested submodule is not in the state'

bash "${stamp}" write "${work}/top" "${record}" ||
	fail 'the record could not be written'
bash "${stamp}" check "${work}/top" "${record}" > "${work}/out.log" 2>&1 ||
	fail 'a fresh record did not match'

# ── A submodule two levels down moves ─────────────────────────────────

leaf="${work}/top/deps/middle/deps/leaf"
echo two > "${leaf}/file"
git -C "${leaf}" commit -q -am two

if bash "${stamp}" check "${work}/top" "${record}" > "${work}/out.log" 2>&1
then
	fail 'a moved nested submodule still matched'
fi
grep -q 'changed: deps/middle/deps/leaf' "${work}/out.log" ||
	fail 'the moved submodule was not named'

# Rebuilt and recorded: matching again.
bash "${stamp}" write "${work}/top" "${record}"
bash "${stamp}" check "${work}/top" "${record}" > "${work}/out.log" 2>&1 ||
	fail 'the new record did not match'

# ── A build flag flips (VENTURE #475) ─────────────────────────────────
#
# libreclaw does not rebuild its executable when MATRIX_GLIB flips, so
# the flag is part of the record: on, then off again, each a mismatch
# that says so; and an empty flag prints nothing, so a record from before
# flags existed still matches a default build.

CLAWT_DEPS_FLAGS='MATRIX_GLIB=1' bash "${stamp}" check "${work}/top" "${record}" \
	> "${work}/out.log" 2>&1 &&
	fail 'turning MATRIX_GLIB on still matched'
grep -q 'building with: MATRIX_GLIB=1' "${work}/out.log" ||
	fail 'the flag that was turned on was not named'

CLAWT_DEPS_FLAGS='MATRIX_GLIB=1' bash "${stamp}" write "${work}/top" "${record}"
CLAWT_DEPS_FLAGS='MATRIX_GLIB=1' bash "${stamp}" check "${work}/top" "${record}" \
	> "${work}/out.log" 2>&1 ||
	fail 'a record with the flag did not match the same flag'

CLAWT_DEPS_FLAGS='' bash "${stamp}" check "${work}/top" "${record}" \
	> "${work}/out.log" 2>&1 &&
	fail 'turning MATRIX_GLIB off still matched'
grep -q 'built with: MATRIX_GLIB=1' "${work}/out.log" ||
	fail 'the flag that was turned off was not named'

CLAWT_DEPS_FLAGS='' bash "${stamp}" write "${work}/top" "${record}"
grep -q '^flags' "${record}" && fail 'an empty flag was written into the record'

# ── No git metadata: nothing to compare ───────────────────────────────

mkdir -p "${work}/exported"
bash "${stamp}" check "${work}/exported" "${work}/none.stamp" > "${work}/out.log" 2>&1 ||
	fail 'an exported tree was refused'
grep -q 'not a git checkout' "${work}/out.log" ||
	fail 'an exported tree was let be without saying so'

# ── The Makefile checks before building and records after ─────────────

recipe="$(sed -n '/^deps:/,/^$/p' Makefile)"
check_line="$(grep -n 'clawt-deps-stamp.sh check' <<< "${recipe}" | cut -d: -f1)"
# shellcheck disable=SC2016 # a make variable, matched literally
build_line="$(grep -n -- '-C $(LIBRECLAW_DIR) all' <<< "${recipe}" | cut -d: -f1)"
write_line="$(grep -n 'clawt-deps-stamp.sh write' <<< "${recipe}" | cut -d: -f1)"
[[ -n "${check_line}" && -n "${build_line}" && -n "${write_line}" ]] ||
	fail "the deps recipe does not check, build and record: ${recipe}"
[[ "${check_line}" -lt "${build_line}" && "${build_line}" -lt "${write_line}" ]] ||
	fail 'the deps recipe does not check before it builds and record after'
grep -q 'clawt-deps-stamp.sh check.*||' <<< "${recipe}" ||
	fail 'a mismatch does not lead anywhere in the deps recipe'
grep -A1 'clawt-deps-stamp.sh check' <<< "${recipe}" | grep -q 'clean-deps' ||
	fail 'a mismatch does not clean the deps'

echo 'test-deps-stamp: OK'
