#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-install-office-worlds.sh - make install puts down every office
# world pack whole.
#
# The -hd world packs keep their models in a models/ subdirectory.  The
# install rule used to hand each world's entries to `install`, which
# says "omitting directory" for a directory and fails, so every
# `make install` failed once the -hd packs shipped.  This runs
# `make install-office-worlds` (the part of `make install` that installs
# the worlds) into a temporary DESTDIR and checks that every file under
# data/office/worlds, the models/ ones included, arrives at the same
# path with the same bytes and mode 644.
#
# Usage: bash tests/test-install-office-worlds.sh
# Example: make test

# make test runs every tests/test-*.sh with `sh`, which is dash on Debian
# and bash in POSIX mode on Fedora; this one needs bash itself.
if [ -z "${BASH_VERSION:-}" ] || shopt -qo posix
then
	exec bash "$0" "$@"
fi

set -euo pipefail

root="$(CDPATH='' cd -- "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
src="${root}/data/office/worlds"
dest="$(mktemp -d "${TMPDIR:-/tmp}/clawt-install-worlds-XXXXXX")"
# The DESTDIR is exclusively ours; remove only that directory on exit.
trap 'rm -rf -- "${dest}"' EXIT
dst="${dest}/usr/share/clawtilla/office/worlds"
failures=0

fail () {
	echo "test-install-office-worlds: $*" >&2
	failures=$((failures + 1))
}

# Without a world that has a subdirectory this test proves nothing.
models="$(find "${src}" -mindepth 3 -path '*-hd/models/*' -type f | wc -l)"
if [[ "${models}" -eq 0 ]]
then
	echo "test-install-office-worlds: no -hd world with a models/ file under ${src}" >&2
	exit 1
fi

# The target below is only what `make install` runs if install calls it.
if ! sed -n '/^install: /,/Install complete/p' "${root}/Makefile" |
	grep -q 'MAKE).* install-office-worlds'
then
	echo "test-install-office-worlds: the install recipe no longer runs install-office-worlds" >&2
	exit 1
fi

if ! make -s --no-print-directory -C "${root}" install-office-worlds \
	DESTDIR="${dest}" PREFIX=/usr DATADIR=/usr/share
then
	echo "test-install-office-worlds: make install-office-worlds failed" >&2
	exit 1
fi

checked=0
while IFS= read -r -d '' f
do
	rel="${f#"${src}"/}"
	if [[ ! -f "${dst}/${rel}" ]]
	then
		fail "not installed: ${rel}"
		continue
	fi
	cmp -s "${f}" "${dst}/${rel}" || fail "installed copy differs: ${rel}"
	mode="$(stat -c %a "${dst}/${rel}")"
	[[ "${mode}" == "644" ]] || fail "mode ${mode}, want 644: ${rel}"
	checked=$((checked + 1))
done < <(find "${src}" -type f -print0)

if [[ "${failures}" -ne 0 ]]
then
	echo "test-install-office-worlds: ${failures} failure(s)" >&2
	exit 1
fi
echo "test-install-office-worlds: ${checked} files installed, ${models} of them under -hd models/"
