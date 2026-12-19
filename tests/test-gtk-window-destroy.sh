#!/bin/sh
# test-gtk-window-destroy.sh - Closing the GTK window logs nothing
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# This file is part of clawtilla.
#
# VENTURE #729: closing ClawtWindow logged "Finalizing GtkScrolledWindow
# ..., but it still has children left: GtkPopoverMenu".  The alerts
# panel's one menu for every notice row is parented to the panel's
# scroller with gtk_widget_set_parent(), and nothing gave it back: the
# scroller was finalized with a child it did not know it had.
#
# The client runs with G_DEBUG=fatal-warnings, so any warning or critical
# during the window's life or its teardown aborts it -- the log handler
# GLib installs for that flag is the one that fails the run -- and the
# window is closed the way a person closes it (WM_DELETE_WINDOW, which
# xdotool's windowquit sends), so dispose and finalize run as they do for
# real.  The client must then exit 0 with no warning in its log.
#
# Behind CLAWT_TEST_INTEGRATION because it needs an X server, a daemon
# and a session bus, none of which `make test` may touch.  The bus is a
# private one (dbus-run-session), so the client cannot hand itself to a
# clawtilla-gtk the person already has open.

set -eu

if [ "${CLAWT_TEST_INTEGRATION:-0}" != "1" ]; then
    echo "test-gtk-window-destroy: skipped (set CLAWT_TEST_INTEGRATION=1)"
    exit 0
fi

BUILD="${CLAWT_BUILD_DIR:-build/debug}"
DISPLAY_NUM="${CLAWT_TEST_DISPLAY:-:97}"

for tool in Xvfb xdotool dbus-run-session gcc pkg-config; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "test-gtk-window-destroy: skipped ($tool is not installed)"
        exit 0
    }
done

[ -x "$BUILD/clawtilla-gtk" ] || {
    echo "test-gtk-window-destroy: skipped (no GTK client in $BUILD)"
    exit 0
}

# Under XDG_RUNTIME_DIR: sockaddr_un.sun_path is 108 bytes and a build
# tree's temporary path is longer than that.
RUN=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/clawt-gtkdestroy-XXXXXX")
XVFB_PID=
DAEMON_PID=

# By pid: never a pattern, which could match somebody else's client.
cleanup () {
    [ -n "$DAEMON_PID" ] && kill "$DAEMON_PID" 2>/dev/null || true
    [ -n "$XVFB_PID" ] && kill "$XVFB_PID" 2>/dev/null || true
    [ -n "$DAEMON_PID" ] && wait "$DAEMON_PID" 2>/dev/null || true
    [ -n "$XVFB_PID" ] && wait "$XVFB_PID" 2>/dev/null || true
    rm -rf "$RUN"
}
trap cleanup EXIT

fail () {
    echo "test-gtk-window-destroy: FAILED: $*"
    [ -f "$RUN/gtk.log" ] && sed 's/^/  gtk: /' "$RUN/gtk.log"
    exit 1
}

cat > "$RUN/config.yaml" <<EOF
daemon:
  tailscale: false
  state_dir: "$RUN/state"
  socket: "$RUN/d.sock"
  automation_dir: "$RUN/pods"
defaults:
  workspace_root: "$RUN/agents"
agents:
  - id: alice
    name: Alice
    runtime:
      autostart: false
EOF

mkdir -p "$RUN/home"

# What a window manager sends when a person clicks a window's close
# button: a WM_PROTOCOLS client message naming WM_DELETE_WINDOW.
cat > "$RUN/close.c" <<'EOF'
#include <X11/Xlib.h>
#include <stdlib.h>
#include <string.h>

int
main(int argc, char **argv)
{
    Display *display;
    XEvent event;

    if (argc != 2 || (display = XOpenDisplay(NULL)) == NULL)
        return 1;

    memset(&event, 0, sizeof(event));
    event.xclient.type = ClientMessage;
    event.xclient.window = (Window)strtoul(argv[1], NULL, 0);
    event.xclient.message_type = XInternAtom(display, "WM_PROTOCOLS", False);
    event.xclient.format = 32;
    event.xclient.data.l[0] = (long)XInternAtom(display, "WM_DELETE_WINDOW",
                                                False);
    event.xclient.data.l[1] = CurrentTime;
    XSendEvent(display, event.xclient.window, False, NoEventMask, &event);
    XCloseDisplay(display);
    return 0;
}
EOF
pkg-config --exists x11 || {
    echo "test-gtk-window-destroy: skipped (no libX11-devel for the closer)"
    exit 0
}
# shellcheck disable=SC2046
gcc -std=gnu89 -Wall -Wextra -Werror -o "$RUN/close" "$RUN/close.c" \
    $(pkg-config --cflags --libs x11) || fail "the closer did not build"

Xvfb "$DISPLAY_NUM" -screen 0 1280x720x24 > "$RUN/xvfb.log" 2>&1 &
XVFB_PID=$!

HOME="$RUN/home" "$BUILD/clawtillad" --config "$RUN/config.yaml" \
    > "$RUN/daemon.log" 2>&1 &
DAEMON_PID=$!

# The client on its own bus, display and home; the script inside waits
# for its window, closes it, and reports the client's exit status.
# fatal-warnings on the client alone: a portal the private bus activates
# inherits the environment and has warnings of its own.  No portals at
# all, since a private bus has none worth asking, no accessibility bus
# (it has none either) and no GL on a server without DRI3.
cat > "$RUN/drive.sh" <<'EOF'
#!/bin/sh
G_DEBUG=fatal-warnings GDK_DEBUG=no-portals GTK_A11Y=none GSK_RENDERER=cairo \
    "$CLIENT" --socket "$SOCKET" > "$LOG" 2>&1 &
pid=$!
wid=
n=0
while [ -z "$wid" ] && [ "$n" -lt 40 ]; do
    sleep 0.5
    kill -0 "$pid" 2>/dev/null || break
    wid=$(xdotool search --onlyvisible --pid "$pid" 2>/dev/null | head -1)
    n=$((n + 1))
done
[ -n "$wid" ] || { echo "no window"; kill "$pid" 2>/dev/null; exit 2; }
# a few seconds for the first refresh to land and the panels to fill
sleep 4
# WM_DELETE_WINDOW to every window the client has (only its toplevel
# takes it).  xdotool's windowquit asks a window manager, and Xvfb has
# none, so the message is sent directly (close.c, below).
for w in $(xdotool search --pid "$pid" 2>/dev/null); do
    "$CLOSE" "$w"
done
n=0
while kill -0 "$pid" 2>/dev/null && [ "$n" -lt 40 ]; do
    sleep 0.5
    n=$((n + 1))
done
if kill -0 "$pid" 2>/dev/null; then
    echo "did not exit"
    kill "$pid"
    exit 3
fi
wait "$pid"
EOF

set +e
env -u WAYLAND_DISPLAY -u XDG_SESSION_TYPE \
    GDK_BACKEND=x11 DISPLAY="$DISPLAY_NUM" \
    GSETTINGS_BACKEND=memory HOME="$RUN/home" \
    XDG_CONFIG_HOME="$RUN/home/.config" XDG_DATA_HOME="$RUN/home/.local" \
    CLOSE="$RUN/close" CLIENT="$BUILD/clawtilla-gtk" SOCKET="$RUN/d.sock" LOG="$RUN/gtk.log" \
    dbus-run-session -- sh "$RUN/drive.sh" > "$RUN/drive.log" 2>&1
status=$?
set -e

[ "$status" -eq 0 ] || fail "the client exited $status ($(cat "$RUN/drive.log"))"

if grep -E "WARNING|CRITICAL|still has children" "$RUN/gtk.log" >/dev/null; then
    fail "the client logged a warning"
fi

echo "test-gtk-window-destroy: ok"
