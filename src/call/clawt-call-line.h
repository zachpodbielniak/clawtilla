/*
 * clawt-call-line.h - One end of a call's media connection
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include "call/clawt-call-media.h"

G_BEGIN_DECLS

/*
 * The most that may wait to be written.  The other end takes sound as fast
 * as the connection carries it, whatever it has played, so more than this
 * waiting is an end that has stopped reading.  Three minutes of speech.
 */
#define CLAWT_CALL_LINE_MAX_QUEUED (8 * 1024 * 1024)

#define CLAWT_TYPE_CALL_LINE (clawt_call_line_get_type())
G_DECLARE_FINAL_TYPE(ClawtCallLine, clawt_call_line, CLAWT, CALL_LINE, GObject)

/**
 * clawt_call_line_new:
 * @stream: the connection; the line closes it
 *
 * Neither reads nor writes until clawt_call_line_start().  Everything
 * happens on the context that is the thread's default then.  From then on
 * the line lives until it has closed: whoever lets go of one that is open
 * calls clawt_call_line_close() first.
 *
 * Returns: (transfer full): one end of a call's media connection
 *
 * Since: 0.107.0
 */
ClawtCallLine *clawt_call_line_new(GIOStream *stream);

/**
 * clawt_call_line_start:
 * @self: a line
 * @first: (nullable): bytes that had already been read from the stream
 *
 * Begins to read.  Nothing is emitted from inside this call.
 *
 * Since: 0.107.0
 */
void clawt_call_line_start(ClawtCallLine *self, GBytes *first);

/**
 * clawt_call_line_send:
 * @self: a line
 * @frame: (transfer full): a frame from clawt_call_media_frame() or its
 *   like
 *
 * Queues a frame.  One that would leave more than
 * %CLAWT_CALL_LINE_MAX_QUEUED waiting closes the line instead.
 *
 * Returns: %FALSE when the line is closed
 *
 * Since: 0.107.0
 */
gboolean clawt_call_line_send(ClawtCallLine *self, GBytes *frame);

/**
 * clawt_call_line_drop_sound:
 * @self: a line
 *
 * Forgets the sound that is queued and has not begun to be written.  What
 * was said over is not worth carrying.
 *
 * Since: 0.107.0
 */
void clawt_call_line_drop_sound(ClawtCallLine *self);

/**
 * clawt_call_line_close:
 * @self: a line
 * @reason: why, for the other end and for #ClawtCallLine::closed
 *
 * Says goodbye and closes, at once when nothing can be written.  Safe to
 * call again.
 *
 * Since: 0.107.0
 */
void clawt_call_line_close(ClawtCallLine *self, const gchar *reason);

/**
 * clawt_call_line_get_queued:
 * @self: a line
 *
 * What the other end has not taken yet.  A picture that is one of many is
 * better not sent than sent behind others.
 *
 * Returns: how many bytes wait to be written
 *
 * Since: 0.109.0
 */
gsize clawt_call_line_get_queued(ClawtCallLine *self);

/**
 * clawt_call_line_is_open:
 * @self: a line
 *
 * Returns: whether frames may still be sent
 *
 * Since: 0.107.0
 */
gboolean clawt_call_line_is_open(ClawtCallLine *self);

/**
 * clawt_call_line_said_goodbye:
 * @self: a line that has closed
 *
 * Returns: whether the other end said that it was leaving, and why; an end
 *   that crashed did not
 *
 * Since: 0.107.0
 */
gboolean clawt_call_line_said_goodbye(ClawtCallLine *self);

G_END_DECLS
