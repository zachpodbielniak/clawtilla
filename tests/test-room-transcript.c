/*
 * test-room-transcript.c - What reaches a transcript on disk
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A transcript is not a log.  It is read back into an agent's context on
 * every rebuild, so what lands in the file is handed to a model again and
 * again -- which is why redaction has to happen on the way in, and why
 * these tests are about the bytes on disk rather than about the objects
 * in memory.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>

#include "clawt-test-util.h"
#include "clawt-store-writer.h"

/* Reads a transcript back as raw text; NULL if it was never written. */
static gchar *
read_transcript(const gchar *dir, const gchar *room_id)
{
    g_autofree gchar *name = g_strdup_printf("%s.ndjson", room_id);
    g_autofree gchar *path = NULL;
    gchar *contents = NULL;

    g_strdelimit(name, "/\\", '_');
    path = g_build_filename(dir, name, NULL);

    /* lines are appended on the store writer (VENTURE #416) */
    clawt_store_writer_flush();

    if (!g_file_get_contents(path, &contents, NULL, NULL))
        return NULL;

    return contents;
}

/*
 * A key in a message body does not reach the file.
 *
 * ClawtRoom::append_to_transcript() has redacted since it was written,
 * with a comment saying exactly why -- and it is inert for every room the
 * manager owns, because they are all built with a NULL transcript path.
 * The manager's own save_room() is what actually writes every transcript
 * on disk, and it did not redact, so no transcript ever had been.
 *
 * The assertion is on the *absence* of the token, which is the half that
 * matters: asserting the marker is present would pass on a build that
 * redacted one occurrence and left another.
 */
static void
test_a_secret_does_not_reach_the_transcript(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-transcript-XXXXXX", NULL);
    g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
    g_autofree gchar *room_id = clawt_room_manager_direct_id("chief", "user");
    g_autofree gchar *written = NULL;
    ClawtRoom *room;
    g_autoptr(ClawtMessage) message = NULL;

    room = clawt_room_manager_get_direct(rooms, "chief", "user");
    g_assert_nonnull(room);

    message = clawt_message_new(room_id, "user",
                                "here is the token ghp_AbCdEfGhIjKlMnOpQrStUvWxYz012345 "
                                "and api_key=sk-0123456789abcdefghijklmnop");
    clawt_room_append(room, message, NULL);

    written = read_transcript(dir, room_id);
    g_assert_nonnull(written);

    g_assert_null(strstr(written, "ghp_AbCdEfGhIjKlMnOpQrStUvWxYz012345"));
    g_assert_null(strstr(written, "sk-0123456789abcdefghijklmnop"));
    g_assert_nonnull(strstr(written, "[REDACTED]"));

    /* The message itself is untouched: redaction is about the file. */
    g_assert_nonnull(strstr(clawt_message_get_body(message), "ghp_"));

    clawt_test_remove_tree(dir);
}

/*
 * The ordinary body survives intact.
 *
 * A redactor that ate real text would be worse than none, and this is the
 * case nobody would notice until an agent read back a mangled sentence.
 */
static void
test_an_ordinary_message_is_written_whole(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-transcript-XXXXXX", NULL);
    g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
    g_autofree gchar *room_id = clawt_room_manager_direct_id("chief", "user");
    g_autofree gchar *written = NULL;
    ClawtRoom *room;
    g_autoptr(ClawtMessage) message = NULL;

    room = clawt_room_manager_get_direct(rooms, "chief", "user");
    message = clawt_message_new(room_id, "user",
                                "summarise yesterday's commits, please");
    clawt_room_append(room, message, NULL);

    written = read_transcript(dir, room_id);
    g_assert_nonnull(written);
    g_assert_nonnull(strstr(written, "summarise yesterday's commits, please"));
    g_assert_null(strstr(written, "[REDACTED]"));

    clawt_test_remove_tree(dir);
}

/*
 * A room created with a display name does not write a transcript named
 * after it.
 *
 * clawt_room_new()'s second argument is a transcript *path*, and the
 * manager passed the room's display name into it -- so a room somebody
 * called "Morning Standup" handed ClawtRoom a second writer aimed at a
 * made-up path.  Measured with the bug put back: a file called
 * "Morning Standup" appears in the daemon's *working directory*, holding
 * a line in the append path's own schema -- a `room` field, and
 * `timestamp` where save_room() writes `ts`.  Two writers, two shapes,
 * one room.
 *
 * So the assertion that discriminates is on the working directory, not
 * on the transcript directory: the stray file never lands in the latter,
 * and a test that only counted files there passed with the bug present.
 */
static void
test_a_named_room_writes_only_under_its_id(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-transcript-XXXXXX", NULL);
    g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
    g_autofree gchar *written = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GDir) listing = NULL;
    const gchar *entry;
    guint files = 0;
    ClawtRoom *room;

    room = clawt_room_manager_create(rooms, "standup", "Morning Standup",
                                     &error);
    g_assert_no_error(error);
    g_assert_nonnull(room);

    message = clawt_message_new("standup", "user", "morning");
    clawt_room_append(room, message, NULL);

    written = read_transcript(dir, "standup");
    g_assert_nonnull(written);
    g_assert_nonnull(strstr(written, "morning"));

    /*
     * Nothing named for the display name, wherever the process happens
     * to be running.  This is the assertion the bug fails.
     */
    g_assert_false(g_file_test("Morning Standup", G_FILE_TEST_EXISTS));

    /* And exactly one transcript, named for the id. */
    listing = g_dir_open(dir, 0, NULL);
    g_assert_nonnull(listing);

    while ((entry = g_dir_read_name(listing)) != NULL) {
        files++;
        g_assert_cmpstr(entry, ==, "standup.ndjson");
    }

    g_assert_cmpuint(files, ==, 1);

    clawt_test_remove_tree(dir);
}

/* Counts non-empty lines in a transcript. */
static guint
transcript_lines(const gchar *dir, const gchar *room_id)
{
    g_autofree gchar *text = read_transcript(dir, room_id);
    g_auto(GStrv) lines = NULL;
    guint count = 0;
    gsize i;

    if (text == NULL)
        return 0;

    lines = g_strsplit(text, "\n", -1);

    for (i = 0; lines[i] != NULL; i++)
        if (lines[i][0] != '\0')
            count++;

    return count;
}

/*
 * Reloading a transcript does not write it back.
 *
 * This is the failure an append-only file is uniquely exposed to, and it
 * is silent: load_room() used to finish with clawt_room_append(), which
 * was harmless only because the rooms it built had no transcript path and
 * the manager rewrote the whole file anyway.  Give those rooms a path --
 * which is the whole migration -- and every daemon start would append the
 * file to itself.  Three restarts and a conversation is eight copies of
 * itself, which is how an append-only file loses one: by burying it.
 *
 * A second manager on the same directory is exactly a restart.
 */
static void
test_loading_a_transcript_does_not_rewrite_it(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-transcript-XXXXXX", NULL);
    g_autofree gchar *room_id = clawt_room_manager_direct_id("chief", "user");
    g_autofree gchar *reloaded = NULL;

    {
        g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
        ClawtRoom *room = clawt_room_manager_get_direct(rooms, "chief",
                                                        "user");
        g_autoptr(ClawtMessage) one =
            clawt_message_new(room_id, "user", "first");
        g_autoptr(ClawtMessage) two =
            clawt_message_new(room_id, "chief", "second");

        clawt_room_append(room, one, NULL);
        clawt_room_append(room, two, NULL);
    }

    g_assert_cmpuint(transcript_lines(dir, room_id), ==, 2);

    /* A restart: a fresh manager over the same directory. */
    {
        g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
        ClawtRoom *room = clawt_room_manager_get_direct(rooms, "chief",
                                                        "user");
        g_autoptr(ClawtMessage) three =
            clawt_message_new(room_id, "user", "third");

        /* Loaded into memory... */
        g_assert_cmpuint(clawt_room_get_message_count(room), ==, 2);
        /* ...and not back into the file. */
        g_assert_cmpuint(transcript_lines(dir, room_id), ==, 2);

        clawt_room_append(room, three, NULL);
        g_assert_cmpuint(transcript_lines(dir, room_id), ==, 3);
    }

    /* And the earlier messages are still the ones that were written. */
    reloaded = read_transcript(dir, room_id);
    g_assert_nonnull(strstr(reloaded, "first"));
    g_assert_nonnull(strstr(reloaded, "second"));
    g_assert_nonnull(strstr(reloaded, "third"));

    clawt_test_remove_tree(dir);
}

/*
 * A line written by the old whole-file writer still loads.
 *
 * Every transcript on this machine was written by it, and it spelled the
 * timestamp `ts` with no `room` field.  A migration that could not read
 * them would lose every conversation there has ever been.
 */
static void
test_an_old_format_line_still_loads(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-transcript-XXXXXX", NULL);
    g_autofree gchar *room_id = clawt_room_manager_direct_id("chief", "user");
    g_autofree gchar *name = NULL;
    g_autofree gchar *path = NULL;
    g_autoptr(ClawtRoomManager) rooms = NULL;
    g_autoptr(GPtrArray) history = NULL;
    ClawtRoom *room;
    ClawtMessage *first;

    name = g_strdup_printf("%s.ndjson", room_id);
    g_strdelimit(name, "/\\", '_');
    path = g_build_filename(dir, name, NULL);

    g_assert_true(g_file_set_contents(path,
        "{\"id\":\"01old\",\"sender\":\"user\",\"body\":\"written by the old writer\","
        "\"ts\":1787538842,\"depth\":0}\n"
        /* And one in the append writer's older spelling, for good measure. */
        "{\"id\":\"01new\",\"room\":\"x\",\"sender\":\"chief\",\"body\":\"and this one\","
        "\"timestamp\":1787538900,\"depth\":1}\n", -1, NULL));

    rooms = clawt_room_manager_new(dir);
    room = clawt_room_manager_get_direct(rooms, "chief", "user");

    g_assert_cmpuint(clawt_room_get_message_count(room), ==, 2);

    history = clawt_room_get_history(room, 0);
    first = g_ptr_array_index(history, 0);

    g_assert_cmpstr(clawt_message_get_body(first), ==,
                    "written by the old writer");
    /* The timestamp came from the file, not from now. */
    g_assert_cmpint(clawt_message_get_timestamp(first), ==, 1787538842);

    {
        ClawtMessage *second = g_ptr_array_index(history, 1);

        g_assert_cmpint(clawt_message_get_timestamp(second), ==, 1787538900);
    }

    clawt_test_remove_tree(dir);
}

/*
 * VENTURE #416: a routed message's transcript line was appended on the
 * daemon's context.  It is a store job now.  With the writer slowed, the
 * append returns at once and the file does not have the line yet; once
 * the writer runs it does, in order.
 *
 * clawt-test: serial /transcript/append-is-off-the-loop
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_append_is_off_the_loop(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-transcript-XXXXXX", NULL);
    g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
    g_autofree gchar *room_id = clawt_room_manager_direct_id("chief", "user");
    g_autofree gchar *name = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *written = NULL;
    g_autoptr(ClawtMessage) first = NULL;
    g_autoptr(ClawtMessage) second = NULL;
    ClawtRoom *room;
    gint64 start;
    gint64 took;

    room = clawt_room_manager_get_direct(rooms, "chief", "user");
    first = clawt_message_new(room_id, "user", "first line");
    second = clawt_message_new(room_id, "chief", "second line");
    name = g_strdup_printf("%s.ndjson", room_id);
    g_strdelimit(name, "/\\", '_');
    path = g_build_filename(dir, name, NULL);

    clawt_store_writer_set_delay(200);
    start = g_get_monotonic_time();
    g_assert_true(clawt_room_append(room, first, NULL));
    g_assert_true(clawt_room_append(room, second, NULL));
    took = g_get_monotonic_time() - start;

    g_assert_cmpint(took, <, 200 * 1000);
    /* queued, not written: a synchronous append would have made the file */
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_assert_cmpuint(clawt_room_get_message_count(room), ==, 2);

    clawt_store_writer_set_delay(0);
    written = read_transcript(dir, room_id);
    g_assert_nonnull(written);
    g_assert_nonnull(strstr(written, "first line"));
    g_assert_true(strstr(written, "first line") < strstr(written, "second line"));

    clawt_test_remove_tree(dir);
}

/*
 * agent rename (0.92.0): which room ids carry the agent, and what each
 * becomes.  A direct room is sorted again -- "alpha" renamed past "user"
 * swaps the halves -- and a conversation with another fleet keeps its id,
 * because both fleets key it.
 */
static void
test_a_room_id_follows_a_renamed_agent(void)
{
    static const struct {
        const gchar *room;
        const gchar *renamed;   /* NULL: unchanged */
    } cases[] = {
        { "dm:kudu:user",           "dm:user:zebra" },
        { "dm:alpha:kudu",          "dm:alpha:zebra" },
        { "dm:alpha:user",          NULL },
        { "dm:kudux:user",          NULL },
        /* a bot, or another fleet's agent, has colons in its name */
        { "dm:kudu:grok:scout",     "dm:grok:scout:zebra" },
        { "dm:grok:scout:kudu",     "dm:grok:scout:zebra" },
        { "dm:oryx:grok:kudu",      NULL },
        { "dm:fleet:lab:owl:kudu",  "dm:fleet:lab:owl:zebra" },
        { "dm:fleet:kudu:owl:oryx", NULL },
        { "session:kudu:s1",        "session:zebra:s1" },
        { "session:oryx:s1",        NULL },
        { "inbox:kudu:support",     "inbox:zebra:support" },
        { "inbox:kudus:support",    NULL },
        { "routine:kudu",           NULL },
        { "standup",                NULL },
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree gchar *got = clawt_room_id_rename_agent(cases[i].room,
                                                           "kudu", "zebra");

        g_assert_cmpstr(got, ==, cases[i].renamed);
    }
}

/*
 * ...and the manager re-keys a direct room in memory from a transcript
 * already moved: the history is found under the new id, the old id is
 * gone, and a group room's member list follows.
 */
static void
test_the_manager_rekeys_a_renamed_agents_rooms(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-transcript-XXXXXX", NULL);
    g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
    g_autofree gchar *old_id = clawt_room_manager_direct_id("kudu", "user");
    g_autofree gchar *new_id = clawt_room_manager_direct_id("zebra", "user");
    g_autofree gchar *old_path = NULL;
    g_autofree gchar *new_path = NULL;
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(ClawtMessage) late = NULL;
    g_autoptr(ClawtMessage) answer = NULL;
    g_autoptr(GPtrArray) history = NULL;
    ClawtRoom *room;
    ClawtRoom *group;

    room = clawt_room_manager_get_direct(rooms, "kudu", "user");
    message = clawt_message_new(old_id, "kudu", "the morning brief");
    clawt_room_append(room, message, NULL);
    group = clawt_room_manager_create(rooms, "standup", NULL, NULL);
    clawt_room_add_member(group, "kudu");
    clawt_store_writer_flush();

    /* The daemon moves the file on the store writer; here, by hand. */
    old_path = clawt_room_manager_get_transcript_path(rooms, old_id);
    new_path = clawt_room_manager_get_transcript_path(rooms, new_id);
    g_assert_cmpint(g_rename(old_path, new_path), ==, 0);

    /* Said after the file was copied: not in it, and not lost either. */
    late = clawt_message_new(old_id, "user", "and the guests?");
    clawt_room_append(room, late, NULL);
    answer = clawt_message_new(old_id, "kudu", "three of them");
    clawt_room_append(room, answer, NULL);

    g_assert_cmpuint(clawt_room_manager_rename_agent(rooms, "kudu", "zebra"),
                     ==, 2);

    g_assert_null(clawt_room_manager_get(rooms, old_id));
    room = clawt_room_manager_get(rooms, new_id);
    g_assert_nonnull(room);
    g_assert_true(clawt_room_has_member(room, "zebra"));
    history = clawt_room_get_history(room, 0);
    g_assert_cmpuint(history->len, ==, 3);
    g_assert_cmpstr(clawt_message_get_body(g_ptr_array_index(history, 0)), ==,
                    "the morning brief");
    g_assert_cmpstr(clawt_message_get_sender_id(
                        g_ptr_array_index(history, 1)), ==, "user");
    g_assert_cmpstr(clawt_message_get_body(g_ptr_array_index(history, 2)), ==,
                    "three of them");
    g_assert_cmpstr(clawt_message_get_sender_id(
                        g_ptr_array_index(history, 2)), ==, "zebra");
    g_assert_cmpstr(clawt_message_get_room_id(
                        g_ptr_array_index(history, 2)), ==, new_id);
    g_assert_true(clawt_room_has_member(group, "zebra"));
    g_assert_false(clawt_room_has_member(group, "kudu"));

    clawt_test_remove_tree(dir);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/transcript/append-is-off-the-loop",
                    test_append_is_off_the_loop);
    g_test_add_func("/transcript/secret-does-not-reach-the-file",
                    test_a_secret_does_not_reach_the_transcript);
    g_test_add_func("/transcript/ordinary-message-is-whole",
                    test_an_ordinary_message_is_written_whole);
    g_test_add_func("/transcript/room-id-follows-a-renamed-agent",
                    test_a_room_id_follows_a_renamed_agent);
    g_test_add_func("/transcript/manager-rekeys-a-renamed-agents-rooms",
                    test_the_manager_rekeys_a_renamed_agents_rooms);
    g_test_add_func("/transcript/named-room-writes-only-under-its-id",
                    test_a_named_room_writes_only_under_its_id);
    g_test_add_func("/transcript/loading-does-not-rewrite",
                    test_loading_a_transcript_does_not_rewrite_it);
    g_test_add_func("/transcript/old-format-still-loads",
                    test_an_old_format_line_still_loads);

    return g_test_run();
}
