#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-one-yaml-glib.sh - matrix-glib brings no yaml-glib of its own
# (VENTURE #475).
#
# Two yaml-glibs in one process register YamlParser and the rest twice --
# a GType clash, not merely duplicate symbols (the libregnum lesson; see
# config.mk on the lrg client).  libreclaw's `make MATRIX_GLIB=1` links
# matrix-glib, its orm-glib and the vodozemac shim into the libreclaw
# executable beside libreclaw's own pinned yaml-glib, so none of those may
# carry another.  At the pins of libreclaw 0.41.0 none does; this fails
# the day one starts to:
#
#   - a yaml-glib checkout, or a libyaml-glib archive, anywhere under
#     deps/libreclaw/deps/matrix-glib;
#   - a global yaml_ symbol defined by any archive matrix-glib's build
#     made (only once MATRIX_GLIB=1 has built them).
#
# Exits 0 when clean, 1 when not, 77 (skipped) when matrix-glib is not
# checked out.

set -euo pipefail

case "${1:-}" in
	-h|--help)
		echo 'Usage: test-one-yaml-glib.sh'
		echo ''
		echo 'Fails if deps/libreclaw/deps/matrix-glib carries a yaml-glib, or'
		echo 'an archive it built defines yaml-glib symbols.'
		echo ''
		echo 'Example: bash tests/test-one-yaml-glib.sh'
		exit 0
		;;
	--license)
		echo 'AGPL-3.0-or-later'
		exit 0
		;;
esac

matrix_dir='deps/libreclaw/deps/matrix-glib'
bad=0

if [[ ! -f "${matrix_dir}/Makefile" ]]
then
	echo "test-one-yaml-glib: ${matrix_dir} is not checked out; skipped"
	exit 77
fi

# A second copy, checked out or built.
copies=$(find "${matrix_dir}" \( -type d -name 'yaml-glib*' \) -o \
	\( -type f -name 'libyaml-glib*' \) 2>/dev/null || true)
if [[ -n "${copies}" ]]
then
	echo 'test-one-yaml-glib: FAIL: matrix-glib carries its own yaml-glib:' >&2
	printf '  %s\n' "${copies}" >&2
	bad=1
fi

# What MATRIX_GLIB=1 built: no archive of it may define a yaml_ symbol.
if command -v nm > /dev/null 2>&1
then
	while IFS= read -r archive
	do
		hits=$(nm -g --defined-only "${archive}" 2>/dev/null \
			| awk 'NF >= 3 { print $3 }' | grep -E '^yaml_' | sort -u || true)
		if [[ -n "${hits}" ]]
		then
			echo "test-one-yaml-glib: FAIL: ${archive} defines yaml-glib symbols:" >&2
			printf '  %s\n' "${hits}" | head -n 5 >&2
			bad=1
		fi
	done < <(find "${matrix_dir}" -type f -name '*.a' 2>/dev/null)
fi

if [[ ${bad} -ne 0 ]]
then
	exit 1
fi

echo 'test-one-yaml-glib: ok (one yaml-glib: libreclaw'"'"'s)'
