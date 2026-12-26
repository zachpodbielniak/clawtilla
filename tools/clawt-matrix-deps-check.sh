#!/usr/bin/env bash
# clawt-matrix-deps-check.sh - Refuse a MATRIX_GLIB=1 build that cannot finish.
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Since 0.94.0 (VENTURE #717) a default `make` builds libreclaw with the
# encrypted Matrix channel: matrix-glib, its orm-glib on SQLCipher,
# libsecret, OpenSSL and the vodozemac shim, which is Rust.  Without this
# check a machine missing one of them found out a minute into the build,
# from deep inside a sub-make: orm-glib's pkg-config error, or cargo not
# found by a recipe three directories down, with nothing saying that
# `make MATRIX_GLIB=0` was the other way out.
#
# So `make deps` runs this first.  It names every missing piece at once,
# with the package that provides it -- read from tools/clawt-install-deps.sh,
# the one table of package names -- and the opt-out.
#
# Exit status: 0 when everything is there, 1 when something is missing.

set -euo pipefail

readonly LICENSE_TEXT='clawt-matrix-deps-check.sh is part of clawtilla.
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

# What the matrix-glib build reaches for, as "kind:name:table-key".  A
# command is looked up on PATH, a module with pkg-config; the table key
# is the clawt-install-deps.sh row that names its package (rustc comes in
# the same package row as cargo).  tests/test-matrix-deps-check.sh fails
# when a key here has no row there.
readonly REQUIREMENTS='
command:cargo:cargo
command:rustc:cargo
module:sqlcipher:sqlcipher
module:libsecret-1:libsecret-1
module:libcrypto:libcrypto
module:gstreamer-rtp-1.0:gstreamer-rtp-1.0
module:gstreamer-sdp-1.0:gstreamer-sdp-1.0
module:gstreamer-webrtc-1.0:gstreamer-webrtc-1.0
'

usage () {
	cat <<'EOF'
Usage: clawt-matrix-deps-check.sh [OPTION]...

Check that this machine can build libreclaw's encrypted Matrix channel
(MATRIX_GLIB=1, the default since clawtilla 0.94.0): cargo and rustc on
PATH, and the sqlcipher, libsecret-1 and libcrypto pkg-config modules,
with gstreamer-rtp-1.0, -sdp-1.0 and -webrtc-1.0 for calls over Matrix.
Names the package for each missing one and the MATRIX_GLIB=0 opt-out.
`make deps` runs it before building anything.

Options:
  --keys        print the install-deps table keys this checks, and exit
  -h, --help    show this help
  --license     show the license

Environment:
  PKG_CONFIG    the pkg-config to ask (default: pkg-config)

Examples:
  tools/clawt-matrix-deps-check.sh            # before a default build
  make deps                                   # runs it for you
  make MATRIX_GLIB=0                          # build without the channel
EOF
}

# The package(s) for one table key: Fedora's always, because that is
# what clawtilla's images are built from, and the detected family's as
# well when it is another one.
packages_named () {
	if [[ $# -ne 1 ]]
	then
		echo 'packages_named() requires 1 positional argument' >&2
		echo 'packages_named <table-key>' >&2
		exit 1
	fi

	local key="${1}"
	local here
	local table
	local fedora
	local other=''

	here="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
	table="${here}/clawt-install-deps.sh"
	fedora="$(bash "${table}" --package "${key}" --distro fedora 2>/dev/null)" ||
		fedora="(no row for ${key} in tools/clawt-install-deps.sh)"
	other="$(bash "${table}" --package "${key}" 2>/dev/null)" || other=''

	if [[ -n "${other}" && "${other}" != "${fedora}" ]]
	then
		echo "Fedora: ${fedora}; here: ${other}"
	else
		echo "Fedora: ${fedora}"
	fi
}

main () {
	local pkg_config="${PKG_CONFIG:-pkg-config}"
	local kind name key line
	local -a missing=()

	while [[ $# -gt 0 ]]
	do
		case "${1}" in
			--keys)
				while IFS=: read -r _ _ key
				do
					[[ -n "${key}" ]] && echo "${key}"
				done <<< "${REQUIREMENTS}"
				exit 0
				;;
			-h|--help)
				usage
				exit 0
				;;
			--license)
				echo "${LICENSE_TEXT}"
				exit 0
				;;
			*)
				echo "clawt-matrix-deps-check: unknown option '${1}'" >&2
				usage >&2
				exit 1
				;;
		esac
	done

	while IFS=: read -r kind name key
	do
		[[ -z "${kind}" ]] && continue

		case "${kind}" in
			command)
				command -v "${name}" > /dev/null 2>&1 && continue
				line="${name} (command) -- $(packages_named "${key}")"
				;;
			module)
				"${pkg_config}" --exists "${name}" > /dev/null 2>&1 && continue
				line="${name} (pkg-config) -- $(packages_named "${key}")"
				;;
		esac
		missing+=("${line}")
	done <<< "${REQUIREMENTS}"

	if [[ ${#missing[@]} -eq 0 ]]
	then
		return 0
	fi

	{
		echo 'error: building libreclaw with the encrypted Matrix channel'
		echo '       (MATRIX_GLIB=1, the default since clawtilla 0.94.0) needs:'
		printf '         %s\n' "${missing[@]}"
		echo '       Install those (make install-deps; on an image-based host,'
		echo '       layer them into the image), or build without the channel:'
		echo '         make MATRIX_GLIB=0'
		echo '       Without it a matrix integration with backend: matrix-glib or'
		echo '       encryption: true cannot start (see docs/getting-started.org).'
	} >&2
	return 1
}

main "$@"
