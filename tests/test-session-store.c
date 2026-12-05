/*
 * test-session-store.c - Session keys, the cap, and the list object
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The key shape is what lc_session_key_parse keeps whole: channel up to
 * the first colon, sender after the last, room everything between.  The
 * list object is the member names session.list builds, including
 * forked_from as JSON null (VENTURE #150, R6).
 */

#include <clawtilla.h>

#include <glib/gstdio.h>

#include "clawt-test-util.h"

#define CLAWT_INSIDE
#include "chat/clawt-session-store.h"
#undef CLAWT_INSIDE

static void
test_session_key_keeps_the_room(void)
{
	g_autofree gchar *room = clawt_session_room_id("chief", "sidone");
	g_autofree gchar *key = NULL;
	g_autofree gchar *agent = NULL;
	g_autofree gchar *sid = NULL;

	g_assert_cmpstr(room, ==, "session:chief:sidone");
	g_assert_true(clawt_session_parse(room, &agent, &sid));
	g_assert_cmpstr(agent, ==, "chief");
	g_assert_cmpstr(sid, ==, "sidone");

	key = clawt_session_key_for_room(room);
	g_assert_cmpstr(key, ==, "clawtilla:session:chief:sidone:user");

	g_assert_false(clawt_session_room_is("dm:chief:user"));
	g_assert_false(clawt_session_room_is("session:chief"));
	g_assert_false(clawt_session_room_is("session::sid"));
	g_assert_null(clawt_session_key_for_room("dm:chief:user"));
	g_assert_null(clawt_session_room_id("chief:a", "sid"));
}

static void
test_drop_reasons(void)
{
	g_autofree gchar *busy = clawt_session_drop_message("busy", FALSE,
							   NULL);
	g_autofree gchar *old = clawt_session_drop_message("unsupported",
							  FALSE, NULL);
	g_autofree gchar *none = clawt_session_drop_message(NULL, FALSE, NULL);
	g_autofree gchar *invalid = clawt_session_drop_message("invalid",
							      FALSE, NULL);
	g_autofree gchar *failed = clawt_session_drop_message("failed", FALSE,
							     "disk full");
	g_autofree gchar *absent = clawt_session_drop_message("absent", FALSE,
							     NULL);
	g_autofree gchar *ok = clawt_session_drop_message("busy", TRUE, NULL);

	g_assert_cmpstr(busy, ==,
			"That session is mid-turn. Nothing was cleared. "
			"Ask again after the turn.");
	g_assert_cmpstr(old, ==, "the agent's libreclaw is too old");
	g_assert_cmpstr(none, ==, "the agent's libreclaw is too old");
	g_assert_cmpstr(invalid, ==,
			"That session key is not one this agent can drop.");
	g_assert_cmpstr(failed, ==, "disk full");
	g_assert_null(absent);
	g_assert_null(ok);
}

static void
test_cap_and_archive_due_and_forked_from(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(ClawtSessionStore) store = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSessionRow) first = NULL;
	g_autoptr(ClawtSessionRow) copied = NULL;
	g_autoptr(ClawtSessionRow) second = NULL;
	g_autoptr(ClawtSessionRow) again = NULL;
	g_autoptr(GPtrArray) open = NULL;
	g_autoptr(GPtrArray) due = NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *object;
	guint i;

	dir = g_dir_make_tmp("clawt-sstore-XXXXXX", &error);
	g_assert_no_error(error);
	path = g_build_filename(dir, "sessions.db", NULL);
	store = clawt_session_store_new(path, &error);
	g_assert_no_error(error);

	first = clawt_session_store_add(store, "chief", "aaaa", NULL, 100,
					2, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(first->name, ==, "New session");
	g_assert_null(first->forked_from);
	g_assert_false(first->archived);

	/* The row is a boxed type. A copy owns its own strings. */
	copied = clawt_session_row_copy(first);
	g_assert_nonnull(copied);
	g_assert_cmpstr(copied->sid, ==, first->sid);
	g_assert_true(copied->sid != first->sid);
	g_assert_cmpstr(copied->agent, ==, first->agent);
	g_assert_cmpstr(copied->name, ==, first->name);
	g_assert_cmpstr(copied->room, ==, first->room);
	g_assert_cmpint(copied->created, ==, first->created);
	g_assert_null(copied->forked_from);

	second = clawt_session_store_add(store, "chief", "bbbb", "plan", 200,
					 2, TRUE, &error);
	g_assert_no_error(error);

	again = clawt_session_store_add(store, "chief", "cccc", NULL, 300,
					2, TRUE, &error);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);
	g_assert_null(again);
	g_assert_nonnull(strstr(error->message, "agents.sessions.max_open"));
	g_clear_error(&error);

	/* Restoring a third does not ask the cap. */
	again = clawt_session_store_add(store, "chief", "cccc", "kept", 300,
					2, FALSE, &error);
	g_assert_no_error(error);
	g_assert_nonnull(again);

	g_assert_true(clawt_session_store_archive(store, "chief", "bbbb",
						  1000, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_session_store_count_open(store, "chief"), ==, 2);

	open = clawt_session_store_list(store, "chief", FALSE);
	g_assert_cmpuint(open->len, ==, 2);

	/* 7 days have not passed. */
	due = clawt_session_store_due(store, 7, 1000 + 6 * 86400);
	g_assert_cmpuint(due->len, ==, 0);
	g_clear_pointer(&due, g_ptr_array_unref);

	due = clawt_session_store_due(store, 7, 1000 + 7 * 86400);
	g_assert_cmpuint(due->len, ==, 1);
	g_clear_pointer(&due, g_ptr_array_unref);

	/* Zero days drops an archived session immediately. */
	due = clawt_session_store_due(store, 0, 1000);
	g_assert_cmpuint(due->len, ==, 1);

	g_assert_true(clawt_session_store_mark_dropped(store, "chief", "bbbb",
						       1001));
	g_clear_pointer(&due, g_ptr_array_unref);
	due = clawt_session_store_due(store, 0, 5000);
	g_assert_cmpuint(due->len, ==, 0);

	builder = json_builder_new();
	clawt_session_add_object(builder, first, 3);
	root = json_node_ref(json_builder_get_root(builder));
	object = json_node_get_object(root);

	{
		const gchar *names[] = {
			"agent", "sid", "name", "room", "last_ts",
			"unread", "archived", "forked_from"
		};
		GList *members = json_object_get_members(object);
		guint n = g_list_length(members);

		g_assert_cmpuint(n, ==, G_N_ELEMENTS(names));

		for (i = 0; i < G_N_ELEMENTS(names); i++)
			g_assert_true(json_object_has_member(object, names[i]));

		g_list_free(members);
	}

	g_assert_true(json_node_is_null(
		json_object_get_member(object, "forked_from")));
	g_assert_cmpint(json_object_get_int_member(object, "unread"), ==, 3);
	g_assert_cmpstr(json_object_get_string_member(object, "room"), ==,
			"session:chief:aaaa");

	/*
	 * The store is still open here. Closing it first lets SQLite drop
	 * its wal files; g_rmdir() would leave the directory behind.
	 */
	g_clear_object(&store);
	clawt_test_remove_tree(dir);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/session-store/key-keeps-the-room",
			test_session_key_keeps_the_room);
	g_test_add_func("/session-store/drop-reasons", test_drop_reasons);
	g_test_add_func("/session-store/cap-archive-forked-from",
			test_cap_and_archive_due_and_forked_from);

	return g_test_run();
}
