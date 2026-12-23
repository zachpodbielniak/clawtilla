/*
 * clawt-line-reader.c - Newline-delimited frames, bounded as they arrive
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-line-reader.h"

#include <string.h>

struct _ClawtLineReader {
    /*
     * Bytes received.  Those before @start have been handed out and are
     * wiped when the buffer is compacted; @scanned is how far past
     * @start a newline is known not to be.
     */
    GString  *buffer;
    gsize     start;
    gsize     scanned;
    gsize     max_line;

    /* Dropping everything up to the next newline: an over-long line. */
    gboolean  skipping;

    /* How the last refused line began, or NULL. */
    gchar    *refused;
};

static void
reader_forget_refused(ClawtLineReader *self)
{
    if (self->refused != NULL)
        explicit_bzero(self->refused, strlen(self->refused));

    g_clear_pointer(&self->refused, g_free);
}

/* Keeps the start of a line being refused: enough to say whose it was. */
static void
reader_note_refused(ClawtLineReader *self, const gchar *base, gsize length)
{
    reader_forget_refused(self);
    self->refused = g_strndup(base,
                              MIN(length, CLAWT_LINE_READER_HEAD_BYTES));
}

ClawtLineReader *
clawt_line_reader_new(gsize max_line)
{
    ClawtLineReader *self = g_new0(ClawtLineReader, 1);

    self->buffer = g_string_new(NULL);
    self->max_line = max_line;

    return self;
}

/* Wipes and forgets everything held, keeping the allocation. */
static void
reader_clear(ClawtLineReader *self)
{
    if (self->buffer->len > 0)
        explicit_bzero(self->buffer->str, self->buffer->len);

    g_string_truncate(self->buffer, 0);
    self->start = 0;
    self->scanned = 0;
}

void
clawt_line_reader_free(ClawtLineReader *self)
{
    if (self == NULL)
        return;

    reader_clear(self);
    reader_forget_refused(self);
    g_string_free(self->buffer, TRUE);
    g_free(self);
}

/*
 * Moves what is still unread to the front, and wipes the bytes it moved
 * off: those were lines already handed out, and one of them may have
 * carried a secret (a recovery key, a token).  Done when bytes arrive
 * rather than per line, so a read holding a thousand small frames costs
 * one move, not a thousand.
 */
static void
reader_compact(ClawtLineReader *self)
{
    gsize remaining;

    if (self->start == 0)
        return;

    remaining = self->buffer->len - self->start;

    if (remaining > 0)
        memmove(self->buffer->str, self->buffer->str + self->start,
                remaining);

    explicit_bzero(self->buffer->str + remaining, self->start);
    g_string_truncate(self->buffer, remaining);
    self->scanned -= self->start;
    self->start = 0;
}

void
clawt_line_reader_append(ClawtLineReader *self,
                         const void      *data,
                         gsize            length)
{
    const gchar *bytes = data;

    g_return_if_fail(self != NULL);

    if (length == 0)
        return;

    if (self->skipping) {
        const gchar *newline = memchr(bytes, '\n', length);

        if (newline == NULL)
            return;

        self->skipping = FALSE;
        length -= (gsize)(newline - bytes) + 1;
        bytes = newline + 1;

        if (length == 0)
            return;
    }

    reader_compact(self);
    g_string_append_len(self->buffer, bytes, (gssize)length);
}

ClawtLineReaderResult
clawt_line_reader_next(ClawtLineReader  *self,
                       gchar           **line,
                       gsize            *length)
{
    const gchar *base;
    const gchar *newline;
    gsize line_length;
    gsize consumed;

    g_return_val_if_fail(self != NULL, CLAWT_LINE_READER_MORE);

    if (line != NULL)
        *line = NULL;

    if (length != NULL)
        *length = 0;

    base = self->buffer->str + self->start;
    newline = memchr(self->buffer->str + self->scanned, '\n',
                     self->buffer->len - self->scanned);

    if (newline == NULL) {
        gsize held = self->buffer->len - self->start;

        self->scanned = self->buffer->len;

        /*
         * Refused before the next read, not after the newline: this is
         * the limit applied to what accumulates.
         */
        if (held > self->max_line) {
            if (length != NULL)
                *length = held;

            reader_note_refused(self, base, held);
            reader_clear(self);
            self->skipping = TRUE;
            return CLAWT_LINE_READER_TOO_LONG;
        }

        return CLAWT_LINE_READER_MORE;
    }

    line_length = (gsize)(newline - base);
    consumed = line_length + 1;

    /* A \r\n peer: the CR is not part of the frame. */
    if (line_length > 0 && base[line_length - 1] == '\r')
        line_length--;

    if (line_length > self->max_line) {
        if (length != NULL)
            *length = line_length;

        reader_note_refused(self, base, line_length);
        self->start += consumed;
        self->scanned = self->start;
        return CLAWT_LINE_READER_TOO_LONG;
    }

    if (line != NULL)
        *line = g_strndup(base, line_length);

    if (length != NULL)
        *length = line_length;

    self->start += consumed;
    self->scanned = self->start;

    return CLAWT_LINE_READER_LINE;
}

gsize
clawt_line_reader_held(ClawtLineReader *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->buffer->len - self->start;
}

const gchar *
clawt_line_reader_get_refused(ClawtLineReader *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->refused;
}
