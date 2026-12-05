/*
 * test-sessions-restore.c - A session transcript comes back at start
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * session:<agent>:<sid> is not a dm room, and clawt_is_valid_id rejects
 * the colon, so the room cannot be made with clawt_room_manager_create.
 * What a restart finds is the ndjson.  load_direct is the path that
 * used to skip every name that was not dm:, incidents or fed
 * (VENTURE #150, R4).
 */

#include <clawtilla.h>

#include <glib/gstdio.h>

#include "clawt-test-util.h"

static void
test_session_transcript_is_restored(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(ClawtRoomManager) manager = NULL;
	g_autoptr(GError) error = NULL;
	ClawtRoom *room;
	g_autoptr(GPtrArray) history = NULL;
	const gchar *line =
		"{\"id\":\"m1\",\"room\":\"session:chief:abc\","
		"\"sender\":\"user\",\"body\":\"keep me\",\"ts\":1,\"depth\":0}\n";

	dir = g_dir_make_tmp("clawt-sess-XXXXXX", &error);
	g_assert_no_error(error);
	g_assert_nonnull(dir);

	path = g_build_filename(dir, "session:chief:abc.ndjson", NULL);
	g_assert_true(g_file_set_contents(path, line, -1, &error));
	g_assert_no_error(error);

	manager = clawt_room_manager_new(dir);
	g_assert_cmpuint(clawt_room_manager_load_direct(manager), >=, 1);

	room = clawt_room_manager_get(manager, "session:chief:abc");
	g_assert_nonnull(room);
	g_assert_true(clawt_room_has_member(room, "user"));
	g_assert_true(clawt_room_has_member(room, "chief"));

	history = clawt_room_get_history(room, 0);
	g_assert_nonnull(history);
	g_assert_cmpuint(history->len, ==, 1);
	g_assert_cmpstr(clawt_message_get_body(
				g_ptr_array_index(history, 0)),
			==, "keep me");

	g_clear_object(&manager);
	clawt_test_remove_tree(dir);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/sessions/transcript-is-restored",
			test_session_transcript_is_restored);

	return g_test_run();
}
