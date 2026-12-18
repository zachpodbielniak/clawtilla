#!/usr/bin/env bash
#
# clawt-deps-stamp.sh - Say whether the vendored deps were built from the
#                       commits now checked out
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# libreclaw builds each bundled dep's archive with a rule that has no
# prerequisites -- `$(HTMX_GLIB_STATIC): ; $(MAKE) -C deps/htmx-glib
# static` -- so once the archive exists, make never enters the dep
# again.  Moving the libreclaw pin to v0.39.3 checked out htmx-glib
# v1.0.1, and `make clean all` linked the v1.0.0 archive still sitting
# in its build tree: two web tests failed until somebody thought of
# `make clean-deps`.  Nothing said the archive was older than the source.
#
# So `make deps` records what it built from: the HEAD of deps/libreclaw
# and of every submodule under it, recursively.  Before the next build,
# a different list -- a pin moved, a submodule updated by hand -- means
# every dep is cleaned and built again from what is checked out now.
#
# The whole tree is rebuilt rather than the one dep that moved, because
# libreclaw's own objects are compiled against its deps' headers and its
# archive rule has no prerequisites either; a pin change is rare, and a
# two-minute rebuild is cheaper than a wrong link.
#
# The build flags that change what libreclaw builds are part of the
# record too: CLAWT_DEPS_FLAGS (the Makefile sets it to MATRIX_GLIB=1 when
# that is on, and leaves it empty otherwise) is one more line, "flags
# <value>".  libreclaw's own build does not notice MATRIX_GLIB being
# flipped -- its executable is a file target that exists -- so without
# this a build with the flag kept the executable built without it, and
# the other way round (VENTURE #475).  Empty prints nothing, so a record
# written before this existed still matches a default build.
#
# What it cannot see: uncommitted edits inside a dep.  That is a dep
# under development, rebuilt by hand in its own tree, and recording a
# diff here would rebuild everything on every edit.  And a tree with no
# git metadata (an exported tarball) has no commits to compare, so the
# check says so and lets the build go ahead as it always did.
#
# Usage: clawt-deps-stamp.sh state <dep-dir>
#        clawt-deps-stamp.sh check <dep-dir> <stamp-file>
#        clawt-deps-stamp.sh write <dep-dir> <stamp-file>
#
#   state   print "<commit> <path>" for the dep and each submodule in it
#   check   exit 0 when the stamp matches what is checked out (or there
#           is nothing to compare), 1 when the deps must be rebuilt --
#           saying why
#   write   record what is checked out now, after a build succeeded
#
# Examples:
#   clawt-deps-stamp.sh state deps/libreclaw
#   clawt-deps-stamp.sh check deps/libreclaw build/deps.stamp || make clean-deps

set -u

usage () {
	echo 'Usage: clawt-deps-stamp.sh state <dep-dir>'
	echo '       clawt-deps-stamp.sh check <dep-dir> <stamp-file>'
	echo '       clawt-deps-stamp.sh write <dep-dir> <stamp-file>'
	echo ''
	echo 'Examples:'
	echo '  clawt-deps-stamp.sh state deps/libreclaw'
	echo '  clawt-deps-stamp.sh check deps/libreclaw build/deps.stamp || make clean-deps'
}

# The dep's own HEAD, then each submodule's checked-out HEAD -- not the
# commit its parent records ($sha1 in foreach), because what was built is
# what is on disk.  Empty when the directory is not a git checkout.
state () {
	local dir="${1}"

	git -C "${dir}" rev-parse --is-inside-work-tree > /dev/null 2>&1 || return 0

	printf '%s .\n' "$(git -C "${dir}" rev-parse HEAD)"
	# shellcheck disable=SC2016 # expanded by git's foreach shell
	git -C "${dir}" submodule --quiet foreach --recursive \
		'printf "%s %s\n" "$(git rev-parse HEAD)" "${displaypath}"' |
		LC_ALL=C sort -k 2

	# The build flags, last: see the header (CLAWT_DEPS_FLAGS).
	if [[ -n "${CLAWT_DEPS_FLAGS:-}" ]]
	then
		printf 'flags %s\n' "${CLAWT_DEPS_FLAGS}"
	fi
}

check () {
	local dir="${1}"
	local stamp="${2}"
	local now

	now="$(state "${dir}")"
	if [[ -z "${now}" ]]
	then
		echo "deps: ${dir} is not a git checkout; not checking which commits its build came from"
		return 0
	fi

	# No record is not a match: the archives on disk may be from any
	# commit, and "it did not say" must not be read as "it said same".
	if [[ ! -f "${stamp}" ]]
	then
		echo "deps: no record of which commits ${dir} was built from; rebuilding every dep"
		return 1
	fi

	if [[ "$(cat "${stamp}")" == "${now}" ]]
	then
		return 0
	fi

	echo "deps: ${dir} has moved since it was built; rebuilding every dep:"
	diff "${stamp}" <(printf '%s\n' "${now}") |
		sed -n -e 's/^< flags /  built with: /p' \
		       -e 's/^> flags /  building with: /p' \
		       -e 's/^> [0-9a-f]* /  changed: /p'
	return 1
}

write () {
	local dir="${1}"
	local stamp="${2}"
	local now

	now="$(state "${dir}")"
	[[ -n "${now}" ]] || return 0
	mkdir -p "$(dirname "${stamp}")" || return 1
	# Renamed into place, so a build interrupted here leaves the old
	# record or none -- never half of one that reads as a match.
	printf '%s\n' "${now}" > "${stamp}.tmp" && mv -f "${stamp}.tmp" "${stamp}"
}

main () {
	case "${1:-}" in
		-h|--help)
			usage
			exit 0
			;;
		--license)
			echo 'clawt-deps-stamp.sh is part of clawtilla.'
			echo 'License: AGPL-3.0-or-later <https://www.gnu.org/licenses/agpl-3.0.html>'
			exit 0
			;;
		state)
			[[ $# -eq 2 ]] || { usage >&2; exit 2; }
			state "${2}"
			;;
		check)
			[[ $# -eq 3 ]] || { usage >&2; exit 2; }
			check "${2}" "${3}"
			;;
		write)
			[[ $# -eq 3 ]] || { usage >&2; exit 2; }
			write "${2}" "${3}"
			;;
		*)
			usage >&2
			exit 2
			;;
	esac
}

main "$@"
