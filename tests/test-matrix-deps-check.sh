#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-matrix-deps-check.sh - a default build refuses early, naming packages
#
# VENTURE #717 made MATRIX_GLIB=1 the default, so cargo, rustc, SQLCipher,
# libsecret and OpenSSL became build dependencies of a plain `make`.
# tools/clawt-matrix-deps-check.sh runs first in `make deps` and names
# what is missing with its Fedora package and the MATRIX_GLIB=0 opt-out.
#
# Checked here, with no package manager and no real toolchain involved:
#   - every table key it names is a row in tools/clawt-install-deps.sh
#     (a key with no row would print "no row" where a package belongs);
#   - with nothing on PATH and a pkg-config that knows nothing, it fails
#     and names rust cargo, sqlcipher-devel, libsecret-devel,
#     openssl-devel, gstreamer1-plugins-bad-free-devel and
#     `make MATRIX_GLIB=0`;
#   - with all of it present it passes and prints nothing;
#   - the Makefile's deps target runs it, and only when MATRIX_GLIB=1,
#     which a plain make is.

set -euo pipefail

CDPATH='' cd "$(dirname "$0")/.."
root="$(pwd)"
check="${root}/tools/clawt-matrix-deps-check.sh"
table="${root}/tools/clawt-install-deps.sh"
work="$(mktemp -d "${TMPDIR:-/tmp}/clawt-matrix-deps-XXXXXX")"

cleanup () {
	rm -rf -- "${work}"
}
trap cleanup EXIT

fail () {
	echo "test-matrix-deps-check: FAIL: $*" >&2
	exit 1
}

# ── every key has a row ───────────────────────────────────────────────
while IFS= read -r key
do
	bash "${table}" --package "${key}" --distro fedora > /dev/null 2>&1 ||
		fail "the check names '${key}', which clawt-install-deps.sh has no row for"
done < <(bash "${check}" --keys)

# ── an empty machine ──────────────────────────────────────────────────
#
# PATH holds bash and dirname and nothing else, so cargo and rustc are
# missing whatever this machine has; the pkg-config answers no to all.
mkdir -p "${work}/bin"
ln -s "$(command -v bash)" "${work}/bin/bash"
ln -s "$(command -v dirname)" "${work}/bin/dirname"
printf '#!/bin/sh\nexit 1\n' > "${work}/no-pkg-config"
chmod +x "${work}/no-pkg-config"

if PATH="${work}/bin" PKG_CONFIG="${work}/no-pkg-config" \
	"${work}/bin/bash" "${check}" > "${work}/empty.out" 2> "${work}/empty.err"
then
	fail 'a machine with none of it passed'
fi

for want in 'rust cargo' 'cargo (command)' 'rustc (command)' \
            sqlcipher-devel libsecret-devel openssl-devel \
            gstreamer1-plugins-bad-free-devel 'make MATRIX_GLIB=0'
do
	grep -qF -- "${want}" "${work}/empty.err" ||
		fail "the refusal does not name '${want}': $(cat "${work}/empty.err")"
done

[[ -s "${work}/empty.out" ]] && fail 'the refusal went to stdout'

# ── a complete machine ────────────────────────────────────────────────
printf '#!/bin/sh\nexit 0\n' > "${work}/bin/cargo"
printf '#!/bin/sh\nexit 0\n' > "${work}/bin/rustc"
printf '#!/bin/sh\nexit 0\n' > "${work}/yes-pkg-config"
chmod +x "${work}/bin/cargo" "${work}/bin/rustc" "${work}/yes-pkg-config"

PATH="${work}/bin" PKG_CONFIG="${work}/yes-pkg-config" \
	"${work}/bin/bash" "${check}" > "${work}/full.out" 2>&1 ||
	fail "a complete machine was refused: $(cat "${work}/full.out")"
[[ -s "${work}/full.out" ]] && fail "a complete machine printed: $(cat "${work}/full.out")"

# ── only one missing names only that one ──────────────────────────────
# shellcheck disable=SC2016 # $2 is the fake pkg-config's, not ours
printf '#!/bin/sh\n[ "$2" = sqlcipher ] && exit 1\nexit 0\n' > "${work}/no-cipher"
chmod +x "${work}/no-cipher"

if PATH="${work}/bin" PKG_CONFIG="${work}/no-cipher" \
	"${work}/bin/bash" "${check}" 2> "${work}/one.err"
then
	fail 'a machine without SQLCipher passed'
fi
grep -qF sqlcipher-devel "${work}/one.err" || fail 'sqlcipher-devel not named'
grep -qF openssl-devel "${work}/one.err" && fail 'openssl-devel named although present'

# ── wired into make deps, for MATRIX_GLIB=1 only ──────────────────────
#
# `make -n` on the check's own target: it has no $(MAKE) in its recipe,
# so a dry run prints it and runs nothing.  deps itself is not dry-run --
# its recipe recurses into libreclaw, which -n would execute anyway.
#
# Run outside whatever make is running this test: `make MATRIX_GLIB=0
# test` exports the setting through MAKEFLAGS, and the "plain make" below
# would then not be plain.
dry () {
	env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL -u MATRIX_GLIB \
		make -s -n -C "${root}" matrix-deps-check "$@" 2>/dev/null
}
grep -qE '^deps:.*\bmatrix-deps-check\b' "${root}/Makefile" ||
	fail 'deps does not depend on matrix-deps-check'
dry MATRIX_GLIB=1 |
	grep -qF clawt-matrix-deps-check.sh ||
	fail 'MATRIX_GLIB=1 does not run the check'
if dry MATRIX_GLIB=0 |
	grep -qF clawt-matrix-deps-check.sh
then
	fail 'MATRIX_GLIB=0 runs the check'
fi
dry |
	grep -qF clawt-matrix-deps-check.sh ||
	fail 'a plain make does not run the check: is MATRIX_GLIB=1 still the default?'

echo 'test-matrix-deps-check: ok'
