/*
 * test-append-line.c - A file of one record per line, on a full disk
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Transcripts, the event log and the media spend ledger are all appended
 * a line at a time.  A line cut short by a full disk used to stay in the
 * file, and the next record, written on a healthy disk, went on the end of
 * it: one line that nothing could read, and a message gone at the next
 * restart (VENTURE #1023).  These ask it of each of the three writers,
 * not of the function they share.
 */

#include <clawtilla.h>

#include "clawt-test-util.h"
#include "clawt-store-writer.h"
#include "integration/clawt-media.h"

#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>

/*
 * Lets @path grow by @more bytes and no further: the kernel then cuts a
 * write exactly as a disk with that much left does.  Nothing may be
 * asserted until room_again(), since the reason could not be written.
 */
static struct rlimit was;

static void
room_for(
	const gchar *path,
	guint        more
){
	struct rlimit limit;
	GStatBuf info = { 0 };

	(void)g_stat(path, &info);
	signal(SIGXFSZ, SIG_IGN);
	getrlimit(RLIMIT_FSIZE, &was);
	limit = was;
	limit.rlim_cur = (rlim_t)info.st_size + more;
	setrlimit(RLIMIT_FSIZE, &limit);
}

static void
room_again(void)
{
	setrlimit(RLIMIT_FSIZE, &was);
}

/* Puts the start of a record, with no newline, at the end of @path. */
static void
leave_a_fragment(
	const gchar *path
){
	FILE *file = g_fopen(path, "a");

	g_assert_nonnull(file);
	g_assert_cmpint(fputs("{\"cut\":\"sho", file), >=, 0);
	g_assert_cmpint(fclose(file), ==, 0);
}

static void
say(
	ClawtRoom   *room,
	const gchar *body
){
	g_autoptr(ClawtMessage) message = clawt_message_new(
		clawt_room_get_id(room), "user", body);

	clawt_room_append(room, message, NULL);
	clawt_store_writer_flush();
}

static void
test_a_transcript_keeps_the_next_message(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-append-XXXXXX", NULL);
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
	ClawtRoom *room = clawt_room_manager_get_direct(rooms, "chief", "user");
	g_autofree gchar *name = g_strdup_printf("%s.ndjson",
	                                         clawt_room_get_id(room));
	g_auto(GStrv) lines = NULL;
	GLogLevelFlags fatal;

	path = g_build_filename(dir, name, NULL);
	say(room, "before");

	fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);
	room_for(path, 20);
	say(room, "while the disk is full");
	room_again();
	g_log_set_always_fatal(fatal);

	say(room, "after");
	leave_a_fragment(path);
	say(room, "after a crash");

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	lines = g_strsplit(text, "\n", -1);
	g_assert_cmpuint(g_strv_length(lines), ==, 5);
	g_assert_nonnull(strstr(lines[0], "\"before\""));
	g_assert_true(g_str_has_prefix(lines[1], "{\"id\""));
	g_assert_nonnull(strstr(lines[1], "\"after\""));
	g_assert_cmpstr(lines[2], ==, "{\"cut\":\"sho");
	g_assert_true(g_str_has_prefix(lines[3], "{\"id\""));
	g_assert_nonnull(strstr(lines[3], "\"after a crash\""));
	g_assert_cmpstr(lines[4], ==, "");

	clawt_test_remove_tree(dir);
}

static void
test_the_event_log_keeps_the_next_event(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-append-XXXXXX", NULL);
	g_autofree gchar *path = NULL;
	g_autofree gchar *name = NULL;
	g_autoptr(ClawtEventLog) log = clawt_event_log_new(dir, 0);
	g_autoptr(ClawtEvent) before = clawt_event_new("test.before", "a");
	g_autoptr(ClawtEvent) full = clawt_event_new("test.full", "a");
	g_autoptr(ClawtEvent) after = clawt_event_new("test.after", "a");
	g_autoptr(GDateTime) when = g_date_time_new_from_unix_utc(
		clawt_event_get_timestamp(before) / G_USEC_PER_SEC);
	g_autoptr(GPtrArray) events = NULL;
	g_autoptr(GError) error = NULL;
	gboolean written;

	/* One day file for all three, whatever the time. */
	clawt_event_set_timestamp(full, clawt_event_get_timestamp(before));
	clawt_event_set_timestamp(after, clawt_event_get_timestamp(before));
	name = g_date_time_format(when, "%Y-%m-%d.ndjson");
	path = g_build_filename(dir, name, NULL);

	g_assert_true(clawt_event_log_append(log, before, NULL));

	room_for(path, 20);
	written = clawt_event_log_append(log, full, &error);
	room_again();

	/* Not reported as written, either. */
	g_assert_false(written);
	g_assert_nonnull(error);
	g_assert_true(clawt_event_log_append(log, after, NULL));

	events = clawt_event_log_read(log, NULL, 0);
	g_assert_cmpuint(events->len, ==, 2);
	{
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_null(strstr(text, "test.full"));
		g_assert_nonnull(strstr(text, "\n{"));
		g_assert_nonnull(strstr(text, "test.after"));
	}

	clawt_test_remove_tree(dir);
}

static void
test_the_spend_ledger_keeps_the_next_charge(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-append-XXXXXX", NULL);
	g_autofree gchar *path = clawt_media_spend_path(dir);
	gint64 micros = 0;
	gint64 calls = 0;
	gboolean written;

	g_assert_true(clawt_media_spend_record(path, "pixellab", "image", "j1",
	                                       1000, -1, NULL));
	room_for(path, 20);
	written = clawt_media_spend_record(path, "pixellab", "image", "j2",
	                                   2000, -1, NULL);
	room_again();

	g_assert_false(written);
	g_assert_true(clawt_media_spend_record(path, "pixellab", "image", "j3",
	                                       4000, -1, NULL));

	clawt_media_spend_since(path, 0, 0, &micros, NULL, &calls);
	g_assert_cmpint(calls, ==, 2);
	g_assert_cmpint(micros, ==, 5000);

	clawt_test_remove_tree(dir);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/append-line/transcript",
	                test_a_transcript_keeps_the_next_message);
	g_test_add_func("/append-line/event-log",
	                test_the_event_log_keeps_the_next_event);
	g_test_add_func("/append-line/media-spend",
	                test_the_spend_ledger_keeps_the_next_charge);

	return g_test_run();
}
