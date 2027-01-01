#!/usr/bin/env bash
# clawt-test-deps-check.sh - Refuse a `make test` this machine cannot pass.
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# clawtilla links GStreamer and looks its elements up when it runs, so a
# machine can build everything and have no pngenc.  The suite then lost
# five binaries to it, each ended by an assertion about a picture, with
# every test behind that one unrun (VENTURE #1133).
#
# So `make test` runs this first.  It names every missing element at once
# with the package that has it, read from tools/clawt-install-deps.sh, the
# one table of package names.  A test binary run by hand skips instead
# (tests/clawt-test-gst.h).
#
# Exit status: 0 when everything is there, 1 when something is missing.

set -euo pipefail

readonly LICENSE_TEXT='clawt-test-deps-check.sh is part of clawtilla.
Copyright (C) 2026 Zach Podbielniak

This program is free software: you can redistribute it and/or modify it
under the terms of the GNU Affero General Public License as published by
the Free Software Foundation, either version 3 of the License, or (at
your option) any later version.

This program is distributed in the hope that it will be useful, but
WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Affero
General Public License for more details.

You should have received a copy of the GNU Affero General Public License
along with this program.  If not, see <https://www.gnu.org/licenses/>.'

# "element:table-key": the key is the clawt-install-deps.sh row that names
# the element's package.
readonly ELEMENTS='
pngenc:pngenc
pngdec:pngenc
jpegenc:pngenc
'

usage () {
	cat <<'EOF'
Usage: clawt-test-deps-check.sh [OPTION]...

Check that this machine has what the test suite needs and a build does
not: the GStreamer elements pngenc, pngdec and jpegenc.  Names the package
of each missing one.  `make test` runs it before the suite.

Options:
  --keys        print the install-deps table keys this checks, and exit
  -h, --help    show this help
  --license     show the license

Environment:
  GST_INSPECT   the gst-inspect to ask (default: gst-inspect-1.0)

Examples:
  tools/clawt-test-deps-check.sh      # before a test run
  make test                           # runs it for you
EOF
}

main () {
	local inspect="${GST_INSPECT:-gst-inspect-1.0}"
	local here
	local element
	local key
	local package
	local -a missing=()

	case "${1:-}" in
		'')
			;;
		--keys)
			sed -n 's/^[^:]*://p' <<< "${ELEMENTS}" | sort -u
			return 0
			;;
		-h|--help)
			usage
			return 0
			;;
		--license)
			echo "${LICENSE_TEXT}"
			return 0
			;;
		*)
			echo "clawt-test-deps-check: unknown option '${1}'" >&2
			usage >&2
			return 1
			;;
	esac

	if ! command -v "${inspect}" > /dev/null 2>&1
	then
		echo "error: the test suite needs ${inspect} (Fedora: gstreamer1)" >&2
		return 1
	fi

	here="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
	while IFS=: read -r element key
	do
		[[ -n "${element}" ]] || continue
		"${inspect}" --exists "${element}" > /dev/null 2>&1 && continue
		package="$(bash "${here}/clawt-install-deps.sh" --package "${key}" \
			--distro fedora 2> /dev/null)" ||
			package="(no row for ${key} in tools/clawt-install-deps.sh)"
		missing+=("${element} -- Fedora: ${package}")
	done <<< "${ELEMENTS}"

	[[ "${#missing[@]}" -gt 0 ]] || return 0

	{
		echo 'error: the test suite needs GStreamer elements that are not here:'
		printf '         %s\n' "${missing[@]}"
		echo '       Install the package (on an image-based host, layer it into'
		echo '       the image); docs/getting-started.org has the other names.'
	} >&2
	return 1
}

main "$@"
