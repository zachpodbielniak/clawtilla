#!/bin/sh
# test-gtk-rooms.sh - Clicking a group room, and typing into it
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# Two null dereferences shipped in the group-rooms change and neither
# was reachable from `make test`: clicking a group room called
# g_hash_table_remove(unread, selected_agent) and sending into one
# called it on the drafts table, with selected_agent NULL by design for
# a room selection.  Both took the client down with nothing in the log,
# and the second did it *after* the message had been routed -- so the
# send worked and the client did not.
#
# The whole suite was green throughout, because nothing in it opens a
# window.  A rule two clients share can be pushed into libclawt and
# tested there; "does this widget survive being clicked" cannot, and
# that is the gap this closes.
#
# Behind CLAWT_TEST_INTEGRATION because it needs an X server, a daemon
# and a real socket, none of which `make test` may touch.

set -eu

if [ "${CLAWT_TEST_INTEGRATION:-0}" != "1" ]; then
    echo "test-gtk-rooms: skipped (set CLAWT_TEST_INTEGRATION=1)"
    exit 0
fi

BUILD="${CLAWT_BUILD_DIR:-build/debug}"

for tool in Xvfb xdotool; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "test-gtk-rooms: skipped ($tool is not installed)"
        exit 0
    }
done

[ -x "$BUILD/clawtilla-gtk" ] || {
    echo "test-gtk-rooms: skipped (no GTK client in $BUILD)"
    exit 0
}

# Under XDG_RUNTIME_DIR: sockaddr_un.sun_path is 108 bytes and a build
# tree's temporary path is longer than that.
RUN=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/clawt-gtkroom-XXXXXX")

GTK_PID=""
DAEMON_PID=""
XVFB_PID=""

# Only what was started here, by pid.  This went by name, and closed the
# client of whoever ran it (VENTURE #1034).
cleanup () {
    for pid in "$GTK_PID" "$DAEMON_PID" "$XVFB_PID"
    do
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    done
    rm -rf "$RUN"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

# Whether a process started here still runs.  One that has died and not
# been waited for still answers kill -0.
is_up () {
    [ -n "$1" ] && kill -0 "$1" 2>/dev/null &&
        ! grep -q '^State:[[:space:]]*Z' "/proc/$1/status" 2>/dev/null
}

# Nor does anything here read or write the files of whoever runs it, or
# find their session bus: the client is one per session, and theirs would
# have been handed the window.
mkdir -m 700 "$RUN/rt" "$RUN/home"
export HOME="$RUN/home" XDG_RUNTIME_DIR="$RUN/rt"
# an address with nothing at it: with none at all, a bus would be started
export DBUS_SESSION_BUS_ADDRESS="unix:path=$RUN/rt/no-bus"
unset XDG_CONFIG_HOME XDG_DATA_HOME XDG_STATE_HOME XDG_CACHE_HOME

fail () {
    echo "test-gtk-rooms: FAILED: $*"
    exit 1
}

# Polls a check until it passes or the deadline runs out.
#
# "Sent" and "delivered" are two different moments, and a fixed sleep
# between them is a race rather than a wait. This one fired: on a loaded
# machine the four seconds ran out before the router had queued the
# message, and the test reported a working delivery as a broken one --
# which is the worse direction, because a red run sends somebody to look
# at routing.
wait_for () {
    seconds="$1"
    shift
    waited=0

    while [ "$waited" -lt "$seconds" ]
    do
        if "$@"
        then
            return 0
        fi

        sleep 1
        waited=$((waited + 1))
    done

    return 1
}

room_says () {
    $CLI room history standup 2>/dev/null | grep -q "$1"
}

bob_has_mail () {
    $CLI mailbox list bob 2>/dev/null | grep -q "waiting"
}

cat > "$RUN/config.yaml" <<EOF
daemon:
  tailscale: false
  state_dir: "$RUN/state"
  socket: "$RUN/d.sock"
  automation_dir: "$RUN/pods"
defaults:
  workspace_root: "$RUN/agents"
  autostart: false
agents:
  - id: alice
    name: Alice
  - id: bob
    name: Bob
  - id: carol
    name: Carol
EOF

# A display of its own.  The X server picks a free number and says which:
# a number written here may be somebody's screen already, and everything
# below would then click on it.
if [ -n "${CLAWT_TEST_DISPLAY:-}" ]
then
    DISPLAY_NUM="$CLAWT_TEST_DISPLAY"
    Xvfb "$DISPLAY_NUM" -screen 0 1280x720x24 -nolisten tcp \
        > "$RUN/xvfb.log" 2>&1 &
    XVFB_PID=$!
    sleep 2
else
    Xvfb -displayfd 3 -screen 0 1280x720x24 -nolisten tcp \
        3> "$RUN/display" > "$RUN/xvfb.log" 2>&1 &
    XVFB_PID=$!
    wait_for 10 test -s "$RUN/display" || fail "Xvfb did not start"
    DISPLAY_NUM=":$(cat "$RUN/display")"
fi

is_up "$XVFB_PID" || fail "Xvfb did not start"

"$BUILD/clawtillad" --config "$RUN/config.yaml" > "$RUN/daemon.log" 2>&1 &
DAEMON_PID=$!
wait_for 20 test -S "$RUN/d.sock" || fail "the daemon did not start"

CLI="$BUILD/clawtilla --socket $RUN/d.sock"
$CLI room create standup --members alice,bob,carol >/dev/null 2>&1 \
    || fail "could not create the room"
$CLI send standup "@alice what do you think?" >/dev/null 2>&1

# GDK_BACKEND, because GTK4 prefers Wayland when WAYLAND_DISPLAY is set
# and would then paint nothing onto the X server this test is watching.
env -u WAYLAND_DISPLAY GDK_BACKEND=x11 DISPLAY="$DISPLAY_NUM" \
    "$BUILD/clawtilla-gtk" --socket "$RUN/d.sock" > "$RUN/gtk.log" 2>&1 &
GTK_PID=$!
sleep 8

is_up "$GTK_PID" || fail "the client did not start"

WID=$(DISPLAY="$DISPLAY_NUM" xdotool search --onlyvisible --name . | head -1)
[ -n "$WID" ] || fail "the client mapped no window"

# The room row sits under the three agents in the sidebar.  A place, not
# a name: GTK shows xdotool no tree, so a sidebar laid out differently
# ends in "never reached the room" with the message in an agent's chat.
DISPLAY="$DISPLAY_NUM" xdotool mousemove --window "$WID" 128 344 click 1
sleep 3

is_up "$GTK_PID" \
    || fail "the client died when a group room was clicked"

DISPLAY="$DISPLAY_NUM" xdotool mousemove --window "$WID" 700 665 click 1
sleep 1
DISPLAY="$DISPLAY_NUM" xdotool type --window "$WID" --delay 30 "@bob take this"
sleep 1
DISPLAY="$DISPLAY_NUM" xdotool key --window "$WID" Return
sleep 4

is_up "$GTK_PID" \
    || fail "the client died after sending into a group room"

# And the message actually went somewhere: into the room's transcript,
# and into the mailbox of the one member it named.
wait_for 20 room_says "@bob take this" \
    || fail "the message never reached the room"

wait_for 20 bob_has_mail \
    || fail "the named member was not delivered to"

# The `@` completion, end to end: typing "@b" offers the one member
# whose id starts with it, clicking the row inserts "bob " at the
# cursor, and the message that arrives names bob.
#
# Driven through the window rather than asserted on fill_mention_list()
# because the two failures worth catching here are not in the matcher:
# a roster that never reached the window offers nothing, and clicking a
# row is where the two crashes in this composer were.  Both look like a
# completion that "just does not work" and neither logs anything.
DISPLAY="$DISPLAY_NUM" xdotool mousemove --window "$WID" 700 665 click 1
sleep 1
DISPLAY="$DISPLAY_NUM" xdotool type --window "$WID" --delay 30 "@b"
sleep 2

# One candidate, so its row is the only one and sits directly above the
# composer.
DISPLAY="$DISPLAY_NUM" xdotool mousemove --window "$WID" 511 608 click 1
sleep 2

is_up "$GTK_PID" \
    || fail "the client died when a completion was chosen"

DISPLAY="$DISPLAY_NUM" xdotool type --window "$WID" --delay 30 "via completion"
sleep 1
DISPLAY="$DISPLAY_NUM" xdotool key --window "$WID" Return
sleep 4

# The trailing space is part of the insert: without it the id runs into
# the next word and names nobody.
wait_for 20 room_says "@bob via completion" \
    || fail "the completion did not insert the member it offered"

# The keyboard: arrow onto a name and take it with Return.
#
# Return is the gesture worth driving rather than asserting about,
# because it means two things in this box. With a row highlighted it
# takes the completion; with none it sends the message, which is what
# typing `/help` and pressing Return has always done. Both are checked,
# and the second is the one a keyboard completion would quietly break.
DISPLAY="$DISPLAY_NUM" xdotool mousemove --window "$WID" 700 665 click 1
sleep 1
DISPLAY="$DISPLAY_NUM" xdotool type --window "$WID" --delay 30 "@"
sleep 2
DISPLAY="$DISPLAY_NUM" xdotool key --window "$WID" Down
sleep 1
DISPLAY="$DISPLAY_NUM" xdotool key --window "$WID" Down
sleep 1
DISPLAY="$DISPLAY_NUM" xdotool key --window "$WID" Return
sleep 2

is_up "$GTK_PID" \
    || fail "the client died taking a completion from the keyboard"

DISPLAY="$DISPLAY_NUM" xdotool type --window "$WID" --delay 30 "by keyboard"
sleep 1
DISPLAY="$DISPLAY_NUM" xdotool key --window "$WID" Return
sleep 4

# Two Downs from nothing is the second member, and the roster is
# ordered as clawtilla.yaml lists it.
wait_for 20 room_says "@bob by keyboard" \
    || fail "Return did not take the highlighted completion"

# And with no row highlighted, Return still sends rather than
# completing -- the regression a keyboard completion invites.
DISPLAY="$DISPLAY_NUM" xdotool mousemove --window "$WID" 700 665 click 1
sleep 1
DISPLAY="$DISPLAY_NUM" xdotool type --window "$WID" --delay 30 "plain @"
sleep 2
DISPLAY="$DISPLAY_NUM" xdotool key --window "$WID" Return
sleep 4

wait_for 20 room_says "plain @" \
    || fail "Return stopped sending while a completion list was open"

echo "test-gtk-rooms: ok"
