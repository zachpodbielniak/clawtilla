/*
 * clawt-line-reader.h - Newline-delimited frames, bounded as they arrive
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private: not in <clawtilla.h>, not scanned into the GIR.  Used by the
 * IPC server and the agent link, the two sockets a peer reaches before
 * it has proved anything, and by the IPC client (VENTURE #926).
 *
 * g_data_input_stream_read_line_async() grows its buffer until it finds
 * a newline, doubling past any buffer size it was given, so a limit
 * applied to the line it returns is a check on memory already committed:
 * a peer that writes bytes and never a newline makes the daemon allocate
 * all of them (VENTURE #741).  This reader holds at most the limit of one
 * unfinished line, and refuses the line the moment it passes it.
 *
 * It also remembers how far it has already looked for a newline, so a
 * frame arriving in many small reads is scanned once rather than once per
 * read (VENTURE #766: rescanning from the start made an 8 MiB frame cost
 * the square of its read count), and it wipes the bytes of every line it
 * has handed out, so a frame that carried a secret leaves no copy in the
 * buffer it arrived in.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef struct _ClawtLineReader ClawtLineReader;

/*
 * CLAWT_LINE_READER_HEAD_BYTES:
 *
 * How much of a refused line's start is kept.  A frame says its version,
 * kind and id before its payload, well inside this.
 *
 * Since: 0.99.0
 */
#define CLAWT_LINE_READER_HEAD_BYTES (512)

/*
 * ClawtLineReaderResult:
 * @CLAWT_LINE_READER_MORE: no whole line yet; read more
 * @CLAWT_LINE_READER_LINE: a line was returned
 * @CLAWT_LINE_READER_TOO_LONG: a line passed the limit and was dropped.
 *   When it had no newline yet the reader skips everything up to the next
 *   one; a caller that cannot carry on closes the connection instead.
 *
 * Since: 0.96.0
 */
typedef enum {
    CLAWT_LINE_READER_MORE,
    CLAWT_LINE_READER_LINE,
    CLAWT_LINE_READER_TOO_LONG
} ClawtLineReaderResult;

/*
 * clawt_line_reader_new:
 * @max_line: the longest line accepted, in bytes, without its newline
 *
 * Returns: (transfer full): an empty reader
 *
 * Since: 0.96.0
 */
ClawtLineReader *clawt_line_reader_new(gsize max_line);

/*
 * clawt_line_reader_free:
 * @self: (nullable): the reader
 *
 * Wipes what it still holds and frees it.
 *
 * Since: 0.96.0
 */
void clawt_line_reader_free(ClawtLineReader *self);

/*
 * clawt_line_reader_append:
 * @self: the reader
 * @data: (array length=length): bytes read from the peer
 * @length: how many
 *
 * Takes bytes on.  While skipping the rest of an over-long line, bytes up
 * to and including its newline are dropped here.
 *
 * Since: 0.96.0
 */
void clawt_line_reader_append(ClawtLineReader *self,
                              const void      *data,
                              gsize            length);

/*
 * clawt_line_reader_next:
 * @self: the reader
 * @line: (out) (transfer full) (nullable): the line, without its newline
 *   or a CR before it, when %CLAWT_LINE_READER_LINE
 * @length: (out) (optional): the line's length; for
 *   %CLAWT_LINE_READER_TOO_LONG, how much of it was seen
 *
 * The next whole line, if there is one.  Call until it says
 * %CLAWT_LINE_READER_MORE after every append.
 *
 * Returns: what was found
 *
 * Since: 0.96.0
 */
ClawtLineReaderResult clawt_line_reader_next(ClawtLineReader  *self,
                                             gchar           **line,
                                             gsize            *length);

/*
 * clawt_line_reader_held:
 * @self: the reader
 *
 * Returns: the bytes held that are not yet part of a returned line
 *
 * Since: 0.96.0
 */
gsize clawt_line_reader_held(ClawtLineReader *self);

/*
 * clawt_line_reader_get_refused:
 * @self: the reader
 *
 * How the last line answered with %CLAWT_LINE_READER_TOO_LONG began, at
 * most %CLAWT_LINE_READER_HEAD_BYTES of it, so a caller can tell whose it
 * was without the reader ever holding more than its limit.
 *
 * Returns: (transfer none) (nullable): the start of the line, until the
 *   next refusal
 *
 * Since: 0.99.0
 */
const gchar *clawt_line_reader_get_refused(ClawtLineReader *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtLineReader, clawt_line_reader_free)

G_END_DECLS
