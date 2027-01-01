/*
 * test-call-portrait.c - An agent's face as a camera picture
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <string.h>

#include "clawtilla.h"
#include "clawt-test-gst.h"
#include "clawt-test-util.h"

#define WIDTH  CLAWT_CALL_PORTRAIT_WIDTH
#define HEIGHT CLAWT_CALL_PORTRAIT_HEIGHT
#define BYTES  (WIDTH * HEIGHT * 3)

static ClawtCallPortrait *
portrait(const gchar *json)
{
	g_autoptr(GBytes) bytes = g_bytes_new(json, strlen(json));
	g_autoptr(JsonObject) face = clawt_call_media_parse_json(bytes);

	g_assert_nonnull(face);
	return clawt_call_portrait_new(face);
}

static guint8 *
paint(ClawtCallPortrait *self, gint64 now_ms, gdouble mouth)
{
	guint8 *rgb = g_malloc0(BYTES);

	clawt_call_portrait_paint(self, now_ms, mouth, rgb);
	return rgb;
}

/* The sides of a JPEG, from its frame header. */
static void
sides(GBytes *jpeg, guint *width, guint *height)
{
	gsize length = 0;
	const guint8 *data = g_bytes_get_data(jpeg, &length);
	gsize i = 2;

	g_assert_cmpuint(length, >, 100);
	g_assert_cmphex(data[0], ==, 0xff);
	g_assert_cmphex(data[1], ==, 0xd8);
	while (i + 9 < length && data[i] == 0xff) {
		if (data[i + 1] >= 0xc0 && data[i + 1] <= 0xc2) {
			*height = ((guint)data[i + 5] << 8) | data[i + 6];
			*width = ((guint)data[i + 7] << 8) | data[i + 8];
			return;
		}
		i += 2 + (((gsize)data[i + 2] << 8) | data[i + 3]);
	}
	g_assert_not_reached();
}

/* The same agent looks the same, another does not, and the mouth moves. */
static void
test_paint(void)
{
	ClawtCallPortrait *chief = portrait("{\"id\":\"chief\"}");
	ClawtCallPortrait *again = portrait("{\"id\":\"chief\"}");
	ClawtCallPortrait *kudu = portrait("{\"id\":\"kudu\"}");
	g_autofree guint8 *shut = paint(chief, 1000, 0.0);
	g_autofree guint8 *same = paint(again, 1000, 0.0);
	g_autofree guint8 *other = paint(kudu, 1000, 0.0);
	g_autofree guint8 *open = paint(chief, 1000, 1.0);
	gsize i;
	gsize differ = 0;

	g_assert_cmpmem(shut, BYTES, same, BYTES);
	g_assert_cmpint(memcmp(shut, other, BYTES), !=, 0);
	for (i = 0; i < BYTES; i++)
		differ += shut[i] != open[i];
	/* A mouth: some of the picture, and by no means all of it. */
	g_assert_cmpuint(differ, >, 100);
	g_assert_cmpuint(differ, <, BYTES / 4);
	clawt_call_portrait_free(chief);
	clawt_call_portrait_free(again);
	clawt_call_portrait_free(kudu);
	clawt_call_portrait_free(NULL);
}

/* What a call carries; and its own picture, or its face when it has none. */
static void
test_draw(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-portrait-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "me.jpg", NULL);
	g_autofree gchar *with = g_strdup_printf("{\"id\":\"chief\","
		"\"avatar\":\"me.jpg\",\"workspace\":\"%s\","
		"\"max_bytes\":1000000}", dir);
	g_autofree gchar *without = g_strdup_printf("{\"id\":\"chief\","
		"\"avatar\":\"gone.jpg\",\"workspace\":\"%s\","
		"\"max_bytes\":1000000}", dir);
	ClawtCallPortrait *face = portrait("{\"id\":\"chief\"}");
	ClawtCallPortrait *kudu = portrait("{\"id\":\"kudu\"}");
	ClawtCallPortrait *pictured = portrait(with);
	ClawtCallPortrait *missing = portrait(without);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) jpeg = clawt_call_portrait_draw(face, 0, 0.0, &error);
	g_autoptr(GBytes) source = NULL;
	g_autoptr(GBytes) own = NULL;
	g_autoptr(GBytes) plain = NULL;
	g_autoptr(GBytes) speaking = NULL;
	guint width = 0;
	guint height = 0;

	if (!CLAWT_TEST_HAS_JPEGENC())
		goto done;
	g_assert_no_error(error);
	sides(jpeg, &width, &height);
	g_assert_cmpuint(width, ==, WIDTH);
	g_assert_cmpuint(height, ==, HEIGHT);
	/* A picture that is named and not there is warned of. */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

	source = clawt_call_portrait_draw(kudu, 0, 0.0, NULL);
	g_assert_true(g_file_set_contents(path, g_bytes_get_data(source, NULL),
		(gssize)g_bytes_get_size(source), NULL));
	own = clawt_call_portrait_draw(pictured, 0, 0.0, &error);
	g_assert_no_error(error);
	g_assert_false(g_bytes_equal(own, jpeg));
	/* A picture has no mouth: the ring round it says that it speaks. */
	speaking = clawt_call_portrait_draw(pictured, 0, 1.0, &error);
	g_assert_no_error(error);
	g_assert_false(g_bytes_equal(own, speaking));
	plain = clawt_call_portrait_draw(missing, 0, 0.0, &error);
	g_assert_no_error(error);
	g_assert_true(g_bytes_equal(plain, jpeg));

done:
	clawt_call_portrait_free(face);
	clawt_call_portrait_free(kudu);
	clawt_call_portrait_free(pictured);
	clawt_call_portrait_free(missing);
	clawt_test_remove_tree(dir);
}

/* No longer than asked, in the shape it had, and never made larger. */
static void
test_shrink(void)
{
	static const gchar bad[] = "this is no picture at all";
	ClawtCallPortrait *face = portrait("{\"id\":\"chief\"}");
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) large = clawt_call_portrait_draw(face, 0, 0.0, &error);
	g_autoptr(GBytes) broken = g_bytes_new_static(bad, sizeof bad);
	g_autoptr(GBytes) small = NULL;
	g_autoptr(GBytes) same = NULL;
	g_autoptr(GBytes) none = NULL;
	guint width = 0;
	guint height = 0;

	clawt_call_portrait_free(face);
	if (!CLAWT_TEST_HAS_JPEGENC())
		return;
	g_assert_no_error(error);
	small = clawt_call_picture_shrink(large, 320, &error);
	g_assert_no_error(error);
	sides(small, &width, &height);
	g_assert_cmpuint(width, ==, 320);
	g_assert_cmpuint(height, ==, 180);
	same = clawt_call_picture_shrink(large, 1920, &error);
	g_assert_no_error(error);
	sides(same, &width, &height);
	g_assert_cmpuint(width, ==, WIDTH);
	g_assert_cmpuint(height, ==, HEIGHT);
	none = clawt_call_picture_shrink(broken, 320, &error);
	g_assert_null(none);
	g_assert_nonnull(error);
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/call-portrait/paint", test_paint);
	g_test_add_func("/call-portrait/draw", test_draw);
	g_test_add_func("/call-portrait/shrink", test_shrink);
	return g_test_run();
}
