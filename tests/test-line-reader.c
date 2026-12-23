/*
 * test-line-reader.c - Frames bounded as they arrive, scanned once
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The reader behind the IPC server and the agent link (VENTURE #741,
 * #766).  Both used to apply their frame cap to a line already read,
 * which g_data_input_stream_read_line_async() had grown without bound to
 * find; and the IPC server rescanned its whole buffer from the first byte
 * after every read.  What is asserted here is what both sockets rely on:
 * a line split across any number of appends comes out whole, an
 * over-long line is refused before its newline arrives, and the reader
 * picks up again at the next newline.
 */

#include <clawtilla.h>

#include "clawt-line-reader.h"

#include <string.h>

static void
append_text(ClawtLineReader *reader, const gchar *text)
{
    clawt_line_reader_append(reader, text, strlen(text));
}

/* A line arriving a byte at a time is one line, without its CR. */
static void
test_a_line_split_across_appends_is_whole(void)
{
    g_autoptr(ClawtLineReader) reader = clawt_line_reader_new(64);
    const gchar *text = "{\"kind\":\"control.hello\"}\r\n{\"next\":1}\n";
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    gsize length = 0;
    gsize i;
    guint lines = 0;

    for (i = 0; text[i] != '\0'; i++) {
        gchar *line = NULL;
        ClawtLineReaderResult found;

        clawt_line_reader_append(reader, &text[i], 1);

        while ((found = clawt_line_reader_next(reader, &line, &length)) ==
               CLAWT_LINE_READER_LINE) {
            if (lines++ == 0)
                first = line;
            else
                second = line;
        }

        g_assert_cmpint(found, ==, CLAWT_LINE_READER_MORE);
    }

    g_assert_cmpuint(lines, ==, 2);
    g_assert_cmpstr(first, ==, "{\"kind\":\"control.hello\"}");
    g_assert_cmpstr(second, ==, "{\"next\":1}");
    g_assert_cmpuint(clawt_line_reader_held(reader), ==, 0);
}

/*
 * The limit is on what accumulates.  Bytes and no newline are refused the
 * moment they pass it -- not when a newline finally arrives, which for a
 * hostile peer is never -- and the reader then holds nothing.
 */
static void
test_an_endless_line_is_refused_before_its_newline(void)
{
    g_autoptr(ClawtLineReader) reader = clawt_line_reader_new(1024);
    gchar chunk[100];
    gchar *line = NULL;
    gsize length = 0;
    guint appends;
    ClawtLineReaderResult found = CLAWT_LINE_READER_MORE;

    memset(chunk, 'a', sizeof chunk);

    for (appends = 0; appends < 100; appends++) {
        clawt_line_reader_append(reader, chunk, sizeof chunk);
        found = clawt_line_reader_next(reader, &line, &length);

        if (found != CLAWT_LINE_READER_MORE)
            break;

        g_assert_cmpuint(clawt_line_reader_held(reader), <=, 1024);
    }

    g_assert_cmpint(found, ==, CLAWT_LINE_READER_TOO_LONG);
    g_assert_null(line);
    g_assert_cmpuint(appends, ==, 10);
    g_assert_cmpuint(length, >, 1024);
    g_assert_cmpuint(clawt_line_reader_held(reader), ==, 0);

    /*
     * The rest of that line is skipped, up to its newline, and the next
     * frame is read as it should be.
     */
    clawt_line_reader_append(reader, chunk, sizeof chunk);
    g_assert_cmpint(clawt_line_reader_next(reader, &line, NULL), ==,
                    CLAWT_LINE_READER_MORE);
    g_assert_cmpuint(clawt_line_reader_held(reader), ==, 0);

    append_text(reader, "tail\n{\"ok\":true}\n");
    g_assert_cmpint(clawt_line_reader_next(reader, &line, &length), ==,
                    CLAWT_LINE_READER_LINE);
    g_assert_cmpstr(line, ==, "{\"ok\":true}");
    g_free(line);
}

/* A whole line over the limit is dropped and the next one still comes. */
static void
test_a_whole_long_line_is_dropped_alone(void)
{
    g_autoptr(ClawtLineReader) reader = clawt_line_reader_new(8);
    gchar *line = NULL;

    append_text(reader, "0123456789\nshort\n");

    g_assert_cmpint(clawt_line_reader_next(reader, &line, NULL), ==,
                    CLAWT_LINE_READER_TOO_LONG);
    g_assert_null(line);
    g_assert_cmpint(clawt_line_reader_next(reader, &line, NULL), ==,
                    CLAWT_LINE_READER_LINE);
    g_assert_cmpstr(line, ==, "short");
    g_free(line);
}

/*
 * How a refused line began can still be asked, whole or endless, so a
 * caller can say whose frame it was -- and only its beginning is kept.
 */
static void
test_a_refused_line_says_how_it_began(void)
{
    g_autoptr(ClawtLineReader) reader = clawt_line_reader_new(1024);
    g_autofree gchar *filler = g_strnfill(2048, 'x');
    gchar *line = NULL;

    g_assert_null(clawt_line_reader_get_refused(reader));

    append_text(reader, "{\"id\":\"r1\",");
    append_text(reader, filler);
    g_assert_cmpint(clawt_line_reader_next(reader, &line, NULL), ==,
                    CLAWT_LINE_READER_TOO_LONG);
    g_assert_true(g_str_has_prefix(clawt_line_reader_get_refused(reader),
                                   "{\"id\":\"r1\",xx"));
    g_assert_cmpuint(strlen(clawt_line_reader_get_refused(reader)), ==,
                     CLAWT_LINE_READER_HEAD_BYTES);

    /* The rest of that line is skipped; the next is refused whole. */
    append_text(reader, "\nsecond");
    append_text(reader, filler);
    append_text(reader, "\nshort\n");
    g_assert_cmpint(clawt_line_reader_next(reader, &line, NULL), ==,
                    CLAWT_LINE_READER_TOO_LONG);
    g_assert_true(g_str_has_prefix(clawt_line_reader_get_refused(reader),
                                   "secondxx"));
    g_assert_cmpint(clawt_line_reader_next(reader, &line, NULL), ==,
                    CLAWT_LINE_READER_LINE);
    g_assert_cmpstr(line, ==, "short");
    g_free(line);
}

/*
 * Many frames in one read, then a partial one: every whole frame comes
 * out, in order, and the partial one is kept for the next read.
 */
static void
test_many_frames_in_one_read(void)
{
    g_autoptr(ClawtLineReader) reader = clawt_line_reader_new(64);
    g_autoptr(GString) text = g_string_new(NULL);
    gchar *line = NULL;
    guint i;

    for (i = 0; i < 1000; i++)
        g_string_append_printf(text, "frame %u\n", i);

    g_string_append(text, "partial");
    clawt_line_reader_append(reader, text->str, text->len);

    for (i = 0; i < 1000; i++) {
        g_autofree gchar *expected = g_strdup_printf("frame %u", i);

        g_assert_cmpint(clawt_line_reader_next(reader, &line, NULL), ==,
                        CLAWT_LINE_READER_LINE);
        g_assert_cmpstr(line, ==, expected);
        g_free(line);
    }

    g_assert_cmpint(clawt_line_reader_next(reader, &line, NULL), ==,
                    CLAWT_LINE_READER_MORE);
    g_assert_cmpuint(clawt_line_reader_held(reader), ==, strlen("partial"));

    append_text(reader, " frame\n");
    g_assert_cmpint(clawt_line_reader_next(reader, &line, NULL), ==,
                    CLAWT_LINE_READER_LINE);
    g_assert_cmpstr(line, ==, "partial frame");
    g_free(line);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/line-reader/split-across-appends",
                    test_a_line_split_across_appends_is_whole);
    g_test_add_func("/line-reader/endless-line-refused",
                    test_an_endless_line_is_refused_before_its_newline);
    g_test_add_func("/line-reader/whole-long-line-dropped",
                    test_a_whole_long_line_is_dropped_alone);
    g_test_add_func("/line-reader/refused-line-says-how-it-began",
                    test_a_refused_line_says_how_it_began);
    g_test_add_func("/line-reader/many-frames-in-one-read",
                    test_many_frames_in_one_read);

    return g_test_run();
}
