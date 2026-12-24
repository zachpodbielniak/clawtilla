/*
 * clawt-descriptors.h - File descriptors: how many, and when they run out
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the library and the daemon's main(): not in <clawtilla.h>,
 * not scanned into the GIR.
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/*
 * Kept back for the operator's own socket and for files: a listener for
 * anybody else turns a connection away rather than use one of these.
 */
#define CLAWT_DESCRIPTORS_RESERVE 64

/* As many as the daemon asks for, when the hard limit allows it. */
#define CLAWT_DESCRIPTORS_WANTED 65536

/*
 * Raises this process's soft limit to its hard one, or to
 * CLAWT_DESCRIPTORS_WANTED if that is less, and remembers what it was.
 * The usual soft limit is 1024, and a daemon of a few dozen agents holds
 * more than that.  For a main() only: it is the whole process's.
 *
 * Returns the soft limit now.
 */
guint clawt_descriptors_raise(void);

/*
 * Puts the soft limit back to what the daemon was started with.  For a
 * child between fork and exec, so async-signal-safe: 1024 is what a
 * program that still uses select() needs, and what it is owed.  Nothing
 * when clawt_descriptors_raise() was never called.
 */
void clawt_descriptors_restore(void);

/*
 * Whether @fd, just opened, is one of the last CLAWT_DESCRIPTORS_RESERVE.
 * The kernel hands out the lowest free number, so the number says how
 * many are in use without counting them.
 */
gboolean clawt_descriptors_scarce(gint fd);

/*
 * A GSocketService that accepts nothing until clawt_accept_start().
 * g_socket_service_new() makes one that is accepting already.
 */
GSocketService *clawt_accept_service_new(void);

/*
 * Accepts @service's connections on the caller's thread-default context,
 * emitting its `incoming` for each, in place of g_socket_service_start().
 *
 * GLib's own loop accepts again at once after a failure.  With no
 * descriptor left the connection stays in the queue, the socket stays
 * readable, and the loop is a busy one that starves everything else in
 * the process.  This one waits a second first, and says so once.
 *
 * @reserve: turn a connection away while descriptors are scarce.  FALSE
 * for the operator's own socket, whose handler decides per connection.
 */
void clawt_accept_start(GSocketService *service, gboolean reserve);

/* In place of g_socket_service_stop(); the listener is still the caller's
 * to close. */
void clawt_accept_stop(GSocketService *service);

G_END_DECLS
