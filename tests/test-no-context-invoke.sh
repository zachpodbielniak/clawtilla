#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-no-context-invoke.sh - src/ must not call g_main_context_invoke()
#
# Copyright (C) 2026
#
# This file is part of clawtilla.
#
# g_main_context_invoke() and g_main_context_invoke_full() run the
# callback on the calling thread when that thread owns the context, and
# when the context is the thread-default and acquire succeeds.  A worker
# that can acquire the daemon's context then touches it off the loop
# (VENTURE #1153).  The hand-back is clawt_store_writer_return().
#
# Comments may name the function.  A call is the name followed by '(',
# outside a comment and outside a string.  An empty src/ is a failure:
# finding nothing to read is not a clean tree.

if [[ -z "${BASH_VERSION:-}" ]]
then
	exec bash "$0" "$@"
fi
set -euo pipefail

usage () {
	printf 'Usage: %s [--help|--license]\n' "$0"
	printf 'Fail if src/ calls g_main_context_invoke() or g_main_context_invoke_full().\n'
	printf '\n'
	printf 'Examples:\n'
	printf '  bash %s\n' "$0"
	printf '  bash %s --help\n' "$0"
	printf '\n'
	printf 'Exit status: 0 when every source file was read and none call it,\n'
	printf '1 when a call is found or no source file was read, 2 on a bad argument.\n'
}

license_text () {
	printf 'SPDX-License-Identifier: AGPL-3.0-or-later\n'
	printf 'GNU Affero General Public License, version 3 or later.\n'
	printf 'https://www.gnu.org/licenses/agpl-3.0.html\n'
}

# Prints file:line of each call.  Returns 1 when there is no source file
# or when a call was found.
lint_sources () {
	local -a sources=()
	local path

	if [[ ! -d src ]]
	then
		printf 'test-no-context-invoke: no source files under src/\n' >&2
		return 1
	fi

	while IFS= read -r -d '' path
	do
		sources+=("${path}")
	done < <(find src -type f \( -name '*.c' -o -name '*.h' \) -print0 | sort -z)

	if [[ "${#sources[@]}" -eq 0 ]]
	then
		printf 'test-no-context-invoke: no source files under src/\n' >&2
		return 1
	fi

	# Comments and strings are blanked in place so a name that only
	# appears there is not a call, and the line number stays the file's.
	if ! awk '
		FNR == 1 {
			in_block = 0
			in_string = 0
			quote = ""
		}
		{
			out = ""
			n = length($0)
			i = 1
			while (i <= n) {
				c = substr($0, i, 1)
				nxt = substr($0, i + 1, 1)
				if (in_block) {
					if (c == "*" && nxt == "/") {
						out = out "  "
						in_block = 0
						i += 2
						continue
					}
					out = out " "
					i++
					continue
				}
				if (in_string) {
					out = out c
					if (c == "\\") {
						if (i < n) {
							out = out substr($0, i + 1, 1)
							i += 2
							continue
						}
					} else if (c == quote) {
						in_string = 0
					}
					i++
					continue
				}
				if (c == "/" && nxt == "*") {
					out = out "  "
					in_block = 1
					i += 2
					continue
				}
				if (c == "/" && nxt == "/") {
					out = out sprintf("%*s", n - i + 1, "")
					break
				}
				if (c == "\"" || c == "'\''") {
					in_string = 1
					quote = c
					out = out c
					i++
					continue
				}
				out = out c
				i++
			}
			if (out ~ /g_main_context_invoke(_full)?[[:space:]]*\(/) {
				printf "%s:%d:%s\n", FILENAME, FNR, $0
				hits++
			}
		}
		END {
			if (hits > 0)
				exit 1
		}
	' "${sources[@]}"
	then
		printf 'test-no-context-invoke: src/ calls g_main_context_invoke()\n' >&2
		return 1
	fi

	return 0
}

main () {
	local repo_dir

	case "${1:-}" in
		-h|--help)
			usage
			exit 0
			;;
		--license)
			license_text
			exit 0
			;;
		'') ;;
		*)
			printf 'Unknown option: %s\n' "$1" >&2
			usage >&2
			exit 2
			;;
	esac

	if [[ "$#" -gt 0 ]]
	then
		printf 'Unknown option: %s\n' "$1" >&2
		usage >&2
		exit 2
	fi

	repo_dir="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." > /dev/null && pwd)"
	cd -- "${repo_dir}"

	lint_sources
	printf 'test-no-context-invoke: OK\n'
}

main "$@"
