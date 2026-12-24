#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# A daemon reply member read with the wrong typed reader gets its
# fallback, silently, on every call: the reader checks the JSON type and
# returns the default when it does not match.  Three have shipped at once
# (VENTURE #796, #829):
#
#   - jitter_seconds, an integer, read with the string reader by the GTK
#     routine editor and lrg's YAML path: an unrelated edit saved it as 0;
#   - restarted, a JSON boolean, read with the int reader by GTK's /reset:
#     "and the agent restarted" was never said;
#   - holds, an array of file names, read with the string reader by GTK
#     and lrg: the import list never showed what was on disk.
#
# Each row names the member, its type on the wire, and the producer that
# writes it -- and the producer is checked first, so the table cannot
# disagree with the daemon without failing here.  Every call in the GTK,
# lrg and web clients that names the member as its second argument is
# then classified by the reader's name.
#
# What this cannot see: a member reached through a variable rather than
# a literal, a call split so the literal is not the second argument, and
# any member not in the table.  It is a guard for these members, not a
# checker of every member.
set -euo pipefail

CDPATH='' cd "$(dirname "$0")/.."

# member|type|producer file|the producer's add call
rows=(
	'jitter_seconds|int|src/task/clawt-routine-calendar.c|json_builder_add_int_value'
	'restarted|boolean|src/core/daemon-relaunch.c|json_builder_add_boolean_value'
	'holds|array|src/core/daemon-agent.c|json_builder_begin_array'
)

classify () {
	local reader="${1}"

	case "${reader}" in
	*has_member*|*get_member*|*set_member_name*|*remove_member*|\
	clawt_lrg_work_field_text|clawt_lrg_work_field_value)
		echo neutral ;;
	*bool*)
		echo boolean ;;
	*_int*|*int64*)
		echo int ;;
	*array*|*strv*|*joined*)
		echo array ;;
	*string*|clawt_web_member|opt_text|nonempty)
		echo string ;;
	*)
		echo unknown ;;
	esac
}

failed=0
scratch="$(mktemp)"
trap 'rm -f "${scratch}"' EXIT

for row in "${rows[@]}"; do
	IFS='|' read -r member type producer add <<<"${row}"

	# The producer first: the member's name, then the add call within the
	# next two lines.
	if ! grep -A2 -F "json_builder_set_member_name(builder, \"${member}\");" \
		"${producer}" >"${scratch}" ||
	   ! grep -q -F "${add}" "${scratch}"; then
		echo "client-member-readers: ${producer} no longer writes" \
		     "\"${member}\" with ${add}; update the table"
		failed=1
		continue
	fi

	# Every reader of it in the three graphical clients.
	grep -rnoE "[A-Za-z_][A-Za-z_0-9]*[[:space:]]*\([[:space:]]*[A-Za-z_][A-Za-z_0-9>.-]*[[:space:]]*,[[:space:]]*\"${member}\"" \
		clients/gtk clients/lrg clients/web >"${scratch}" || true

	while IFS= read -r hit; do
		where="${hit%%:*}"
		rest="${hit#*:}"
		line="${rest%%:*}"
		call="${rest#*:}"
		reader="${call%%(*}"
		reader="${reader//[[:space:]]/}"
		kind="$(classify "${reader}")"

		if [ "${kind}" = neutral ] || [ "${kind}" = unknown ]; then
			continue
		fi

		if [ "${kind}" != "${type}" ]; then
			echo "client-member-readers: ${where}:${line}: \"${member}\"" \
			     "is ${type} on the wire, read with ${reader} (${kind})"
			failed=1
		fi
	done <"${scratch}"
done

if [ "${failed}" -ne 0 ]; then
	echo "client-member-readers: FAILED"
	exit 1
fi

echo "client-member-readers: OK"
