#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Text cut at a fixed number of bytes can end in the middle of a
# character, and half a character is not text: JSON made from it is
# refused whole by whoever reads it, GTK draws nothing, and a retry sends
# the same bytes again.  clawt_utf8_cap() and clawt_utf8_truncate() cut
# between characters, so a g_strndup() to a constant is refused here.
#
# What this cannot see: a cut whose length is a variable, a "\0" written
# into a buffer, or a printf precision.  It reads clawtilla's own C.
set -eu

CDPATH='' cd "$(dirname "$0")/.."

# Text that is ASCII, is only searched, or is never shown:
#   the view desk's token is hex; the trace's heads are lowered text it
#   looks for words in; the line reader keeps raw bytes.
allowed='^(src/view/clawt-view-desk\.c|src/usage/clawt-usage-trace\.c|src/clawt-line-reader\.c):'

# Statements, not lines: a call is often folded.
offenders="$(find src clients plugins -name '*.c' -exec awk '
	FNR == 1 { text = "" }
	{
		text = text $0
		while ((at = index(text, ";")) > 0) {
			one = substr(text, 1, at)
			text = substr(text, at + 1)
			if (one ~ /g_strndup[ \t]*\(.*,[ \t]*(MIN[ \t]*\([^,]*,[ \t]*)?\(?(gsize\))?([A-Z][A-Z0-9_]+|[0-9][0-9]+)[ \t]*\)/ &&
			    one !~ /g_strndup[ \t]*\(g_bytes_get_data[^;]*g_bytes_get_size/)
				print FILENAME ": " one
		}
		text = text " "
	}
	' {} + | grep -vE "${allowed}" || true)"

if [ -n "${offenders}" ]
then
	echo 'utf8-cuts: text cut at a byte count:' >&2
	echo "${offenders}" >&2
	echo 'Use clawt_utf8_cap(), or add the file to the list here with why it is not text.' >&2
	exit 1
fi

echo 'utf8-cuts: OK'
