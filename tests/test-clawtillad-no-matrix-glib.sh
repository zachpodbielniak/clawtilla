#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-clawtillad-no-matrix-glib.sh - clawtilla links no matrix-glib and
# no SQLCipher (VENTURE #475, decision 0b6f1393).
#
# libreclaw's encrypted Matrix channel keeps its store in SQLCipher, and
# SQLCipher and plain SQLite export the same unversioned sqlite3_*
# symbols: whichever comes first in a process serves every caller in it.
# clawtillad's memory store and transcript index need plain SQLite's FTS5,
# which Fedora's SQLCipher lacks, so the channel lives only in the
# `libreclaw` executable (`make MATRIX_GLIB=1`) and an encrypted Matrix
# agent runs as a libreclaw process.  libreclaw's own
# test-embedded-no-matrix-glib.sh holds liblc to that; this holds what
# clawtilla builds from it: the daemon, every other binary, and the
# library, static and shared -- whatever MATRIX_GLIB was.
#
# Fails on a global symbol, defined or wanted, from matrix-glib
# (matrix_), orm-glib (orm_), the vodozemac shim (mvz_), SQLCipher's own
# API (sqlite3_key, sqlite3_rekey, sqlcipher_) or libreclaw's encrypted
# Matrix archive (lc_matrix_* other than liblc's lc_matrix_channel_*,
# lc_matrix_backend_* and, since libreclaw 0.44.0, lc_matrix_tools_* --
# the Matrix tools' interface and file confinement, which live in liblc;
# their matrix-glib implementation is lc_matrix_glib_*, still refused),
# and on libsqlcipher in any NEEDED list.  The allowlist is libreclaw's
# own test-embedded-no-matrix-glib.sh's.
#
# Environment: CLAWT_BUILD_DIR, the build tree (default build/release).
# Exits 0 when clean, 1 when not, 77 (skipped) when nothing is built or
# nm/readelf are missing.

set -euo pipefail

case "${1:-}" in
	-h|--help)
		echo 'Usage: CLAWT_BUILD_DIR=build/release test-clawtillad-no-matrix-glib.sh'
		echo ''
		echo 'Fails if clawtillad, another clawtilla binary or libclawt names a'
		echo 'matrix-glib, orm-glib, vodozemac-shim or SQLCipher symbol, or'
		echo 'needs libsqlcipher.'
		echo ''
		echo 'Example: CLAWT_BUILD_DIR=build/release bash tests/test-clawtillad-no-matrix-glib.sh'
		exit 0
		;;
	--license)
		echo 'AGPL-3.0-or-later'
		exit 0
		;;
esac

build_dir="${CLAWT_BUILD_DIR:-build/release}"
forbidden='^(matrix_|lc_matrix_|orm_|mvz_|sqlite3_key|sqlite3_rekey|sqlcipher_)'
allowed='^lc_matrix_(channel|backend|tools)_'
bad=0
checked=()

if ! command -v nm > /dev/null 2>&1 || ! command -v readelf > /dev/null 2>&1
then
	echo 'test-clawtillad-no-matrix-glib: nm or readelf missing; skipped'
	exit 77
fi

if [[ ! -x "${build_dir}/clawtillad" ]]
then
	echo "test-clawtillad-no-matrix-glib: ${build_dir}/clawtillad not built; skipped"
	exit 77
fi

check_file () {
	if [[ $# -ne 1 ]]
	then
		echo 'check_file() requires 1 positional argument'
		echo 'check_file <binary-or-library>'
		exit 1
	fi

	local file="${1}"
	local hits

	# Global symbols only: the last column of `nm -g`, defined or U.
	hits=$(nm -g "${file}" 2>/dev/null | awk 'NF >= 2 { print $NF }' \
		| grep -E "${forbidden}" | grep -Ev "${allowed}" | sort -u || true)
	if [[ -n "${hits}" ]]
	then
		echo "test-clawtillad-no-matrix-glib: FAIL: ${file} names:" >&2
		printf '  %s\n' "${hits}" >&2
		bad=1
	fi

	# An archive has no NEEDED list; a link of it would show in the binary.
	if [[ "${file}" != *.a ]] && readelf -d "${file}" 2>/dev/null | grep -q 'NEEDED.*libsqlcipher'
	then
		echo "test-clawtillad-no-matrix-glib: FAIL: ${file} needs libsqlcipher" >&2
		bad=1
	fi

	checked+=("$(basename "${file}")")
}

# Every top-level ELF executable and the library, both kinds.
for file in "${build_dir}"/*
do
	[[ -f "${file}" && ! -L "${file}" ]] || continue
	case "${file}" in
		*.a)
			check_file "${file}"
			;;
		*)
			if [[ -x "${file}" || "${file}" == *.so* ]] &&
				head -c 4 "${file}" | grep -q 'ELF'
			then
				check_file "${file}"
			fi
			;;
	esac
done

if [[ ${bad} -ne 0 ]]
then
	exit 1
fi

echo "test-clawtillad-no-matrix-glib: ok (${checked[*]})"
