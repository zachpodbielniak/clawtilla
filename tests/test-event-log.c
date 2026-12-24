/*
 * test-event-log.c - Reading events back without reading everything
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawt_event_log_read() was called from an IPC handler, on the daemon's
 * main context, with the requesting client blocked and every agent
 * waiting behind it; it is read on a worker since VENTURE #933, whose
 * cost for a rare subject is test-event-log-old-days.c's.  It used to
 * open every retained day file, parse
 * every line into a ClawtEvent, and only then throw all but the last
 * @limit away -- so a fleet publishing fifty thousand events a day, with
 * the default thirty-day retention, built and discarded one and a half
 * million JsonParsers to answer a request for two hundred.
 *
 * The correctness tests here would pass against that version.  The one
 * that would not is /event-log/limited-read-stops-early: it asks whether the work was actually
 * avoided, by comparing a limited read against a full one over the same
 * corpus.
 */

#include <clawtilla.h>

#include "clawt-test-util.h"

#include <string.h>

/*
 * Days of history, oldest first, with @per_day events in each.
 *
 * Written by hand rather than through clawt_event_log_append(), because
 * the point is to control which *day file* each event lands in -- append
 * always writes today's.
 */
static void
write_history(const gchar *dir, guint days, guint per_day,
              const gchar *subject)
{
    guint day;

    for (day = 0; day < days; day++) {
        g_autofree gchar *name = g_strdup_printf("2026-%02u-%02u.ndjson",
                                                 (day / 28) + 1,
                                                 (day % 28) + 1);
        g_autofree gchar *path = g_build_filename(dir, name, NULL);
        g_autoptr(GString) body = g_string_new(NULL);
        guint i;

        for (i = 0; i < per_day; i++) {
            g_string_append_printf(
                body,
                "{\"kind\":\"agent.typing\",\"subject\":\"%s\","
                "\"at\":%u,\"detail\":{\"n\":\"d%u-%u\"}}\n",
                subject, day * per_day + i, day, i);
        }

        g_assert_true(g_file_set_contents(path, body->str, -1, NULL));
    }
}

/* The most recent @limit, and in the order a reader renders them. */
static void
test_a_limited_read_is_the_newest_and_in_order(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog-XXXXXX", NULL);
    g_autoptr(ClawtEventLog) log = NULL;
    g_autoptr(GPtrArray) events = NULL;

    g_assert_nonnull(dir);
    write_history(dir, 4, 5, "chief");

    log = clawt_event_log_new(dir, 30);
    events = clawt_event_log_read(log, NULL, 3);

    g_assert_cmpuint(events->len, ==, 3);

    /*
     * The last three written, oldest first: day 3's events 2, 3 and 4.
     * Asserted on the values rather than only on the count -- a reader
     * that walked backwards and forgot to put them back in order
     * returns three of the right events in the wrong sequence, and a
     * count cannot see that.
     */
    {
        ClawtEvent *first = g_ptr_array_index(events, 0);
        ClawtEvent *last = g_ptr_array_index(events, 2);

        g_assert_cmpstr(clawt_event_get_detail(first, "n"), ==, "d3-2");
        g_assert_cmpstr(clawt_event_get_detail(last, "n"), ==, "d3-4");
    }

    clawt_test_remove_tree(dir);
}

/* A limit larger than the history returns the history. */
static void
test_a_limit_past_the_end_returns_everything(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog2-XXXXXX", NULL);
    g_autoptr(ClawtEventLog) log = NULL;
    g_autoptr(GPtrArray) events = NULL;

    write_history(dir, 3, 2, "chief");

    log = clawt_event_log_new(dir, 30);
    events = clawt_event_log_read(log, NULL, 100);

    g_assert_cmpuint(events->len, ==, 6);

    {
        ClawtEvent *first = g_ptr_array_index(events, 0);

        g_assert_cmpstr(clawt_event_get_detail(first, "n"), ==, "d0-0");
    }

    clawt_test_remove_tree(dir);
}

/* And no limit at all is still the whole history. */
static void
test_no_limit_reads_everything(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog3-XXXXXX", NULL);
    g_autoptr(ClawtEventLog) log = NULL;
    g_autoptr(GPtrArray) events = NULL;

    write_history(dir, 5, 4, "chief");

    log = clawt_event_log_new(dir, 30);
    events = clawt_event_log_read(log, NULL, 0);

    g_assert_cmpuint(events->len, ==, 20);

    clawt_test_remove_tree(dir);
}

/*
 * The subject filter, and the substring shortcut that precedes it.
 *
 * A line that does not contain the subject as a substring cannot be
 * about it, which is what makes skipping the parse safe.  The reverse is
 * not true -- a line mentioning "chief" in a detail is not necessarily
 * about chief -- so the parsed comparison has to stay, and this checks
 * it does.
 */
static void
test_the_subject_filter_still_compares_the_parsed_field(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog4-XXXXXX", NULL);
    g_autofree gchar *path = NULL;
    g_autoptr(ClawtEventLog) log = NULL;
    g_autoptr(GPtrArray) events = NULL;
    const gchar *body =
        "{\"kind\":\"agent.typing\",\"subject\":\"chief\",\"at\":1,"
        "\"detail\":{\"n\":\"real\"}}\n"
        /* Mentions chief, is about somebody else. */
        "{\"kind\":\"agent.typing\",\"subject\":\"scribe\",\"at\":2,"
        "\"detail\":{\"note\":\"asked chief\"}}\n"
        /* Does not mention it at all. */
        "{\"kind\":\"agent.typing\",\"subject\":\"scribe\",\"at\":3,"
        "\"detail\":{\"n\":\"other\"}}\n";

    path = g_build_filename(dir, "2026-01-01.ndjson", NULL);
    g_assert_true(g_file_set_contents(path, body, -1, NULL));

    log = clawt_event_log_new(dir, 30);
    events = clawt_event_log_read(log, "chief", 10);

    g_assert_cmpuint(events->len, ==, 1);
    g_assert_cmpstr(clawt_event_get_detail(g_ptr_array_index(events, 0), "n"),
                    ==, "real");

    clawt_test_remove_tree(dir);
}

/* A truncated line is skipped rather than throwing the file away. */
static void
test_a_malformed_line_does_not_lose_the_file(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog5-XXXXXX", NULL);
    g_autofree gchar *path = NULL;
    g_autoptr(ClawtEventLog) log = NULL;
    g_autoptr(GPtrArray) events = NULL;
    const gchar *body =
        "{\"kind\":\"agent.typing\",\"subject\":\"chief\",\"at\":1,"
        "\"detail\":{\"n\":\"before\"}}\n"
        "{\"kind\":\"agent.typing\",\"subj\n"
        "{\"kind\":\"agent.typing\",\"subject\":\"chief\",\"at\":3,"
        "\"detail\":{\"n\":\"after\"}}\n";

    path = g_build_filename(dir, "2026-01-01.ndjson", NULL);
    g_assert_true(g_file_set_contents(path, body, -1, NULL));

    log = clawt_event_log_new(dir, 30);
    events = clawt_event_log_read(log, NULL, 10);

    g_assert_cmpuint(events->len, ==, 2);

    clawt_test_remove_tree(dir);
}

/*
 * The one that fails against the old reader.
 *
 * Every test above passes whether or not the work is avoided, because
 * they assert on the answer and the answer was already right.  This one
 * asks whether a limited read stops: it compares the same corpus read
 * with a small limit against the same corpus read whole.
 *
 * A ratio rather than a wall-clock constant, so it does not depend on
 * how fast this machine is.  The margin is deliberately huge -- the old
 * reader does the *identical* work in both arms, so it lands at roughly
 * 1.0, while a reader that stops after one day of thirty is far below
 * the quarter asked for here.
 */
static void
test_a_limited_read_does_not_parse_the_whole_history(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog6-XXXXXX", NULL);
    g_autoptr(ClawtEventLog) log = NULL;
    gint64 limited;
    gint64 whole;
    gint64 started;

    write_history(dir, 28, 1500, "chief");

    log = clawt_event_log_new(dir, 30);

    /* Warm the page cache so this measures parsing, not disk. */
    {
        g_autoptr(GPtrArray) warm = clawt_event_log_read(log, NULL, 0);

        g_assert_cmpuint(warm->len, ==, 28 * 1500);
    }

    started = g_get_monotonic_time();
    {
        g_autoptr(GPtrArray) few = clawt_event_log_read(log, NULL, 20);

        g_assert_cmpuint(few->len, ==, 20);
    }
    limited = g_get_monotonic_time() - started;

    started = g_get_monotonic_time();
    {
        g_autoptr(GPtrArray) all = clawt_event_log_read(log, NULL, 0);

        g_assert_cmpuint(all->len, ==, 28 * 1500);
    }
    whole = g_get_monotonic_time() - started;

    g_test_message("limited %" G_GINT64_FORMAT " us, whole %"
                   G_GINT64_FORMAT " us", limited, whole);

    g_assert_cmpint(limited * 4, <, whole);

    clawt_test_remove_tree(dir);
}

/* One event's line, @pad characters of detail long. */
static void
add_line(GString *body, const gchar *subject, gint64 ts, gsize pad)
{
    g_autofree gchar *filler = g_strnfill(pad, 'x');

    g_string_append_printf(body,
                           "{\"kind\":\"agent.typing\",\"subject\":\"%s\","
                           "\"ts\":%" G_GINT64_FORMAT ","
                           "\"detail\":{\"pad\":\"%s\"}}\n",
                           subject, ts, filler);
}

static void
write_day(const gchar *dir, const gchar *day, const GString *body)
{
    g_autofree gchar *name = g_strdup_printf("%s.ndjson", day);
    g_autofree gchar *path = g_build_filename(dir, name, NULL);

    g_assert_true(g_file_set_contents(path, body->str, (gssize)body->len,
                                      NULL));
}

/*
 * Lines meet the edges of the pieces a file is read in.
 *
 * The file is read from its end in chunks of 64 KiB, so a newline, a
 * line's first byte and a line longer than several chunks each fall on
 * an edge somewhere in here: every length around a chunk's, and one of
 * five of them.
 */
static void
test_lines_across_a_chunk_are_whole_and_in_order(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog7-XXXXXX", NULL);
    g_autoptr(GString) body = g_string_new(NULL);
    g_autoptr(ClawtEventLog) log = clawt_event_log_new(dir, 30);
    g_autoptr(GPtrArray) events = NULL;
    gint64 ts = 0;
    guint i;

    for (i = 0; i < 120; i++)
        add_line(body, "chief", ++ts, 65536 - 110 + i);
    add_line(body, "chief", ++ts, 5 * 65536);
    for (i = 0; i < 2000; i++)
        add_line(body, "chief", ++ts, i % 97);
    write_day(dir, "2026-01-01", body);

    events = clawt_event_log_read(log, "chief", 0);

    g_assert_cmpuint(events->len, ==, (guint)ts);
    for (i = 0; i < events->len; i++)
        g_assert_cmpint(clawt_event_get_timestamp(
                            g_ptr_array_index(events, i)), ==, i + 1);

    clawt_test_remove_tree(dir);
}

/*
 * A line past the cap is skipped, and only it.
 *
 * Newest first, the line is met before the event under it, so a reader
 * that gave up there would lose the older half of the day.
 */
static void
test_a_line_past_the_cap_costs_only_itself(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog8-XXXXXX", NULL);
    g_autoptr(GString) body = g_string_new(NULL);
    g_autoptr(ClawtEventLog) log = clawt_event_log_new(dir, 30);
    g_autoptr(GPtrArray) events = NULL;

    add_line(body, "chief", 1, 10);
    add_line(body, "chief", 2, 5 * 1024 * 1024);
    add_line(body, "chief", 3, 10);
    write_day(dir, "2026-01-01", body);

    /* A day that is nothing but one, with no newline at all. */
    g_string_assign(body, "");
    add_line(body, "chief", 4, 5 * 1024 * 1024);
    g_string_truncate(body, body->len - 1);
    write_day(dir, "2026-01-02", body);

    events = clawt_event_log_read(log, NULL, 10);

    g_assert_cmpuint(events->len, ==, 2);
    g_assert_cmpint(clawt_event_get_timestamp(g_ptr_array_index(events, 0)),
                    ==, 1);
    g_assert_cmpint(clawt_event_get_timestamp(g_ptr_array_index(events, 1)),
                    ==, 3);

    clawt_test_remove_tree(dir);
}

/* The line being appended as the file is read: half of it is not an event. */
static void
test_a_line_still_being_written_is_left_for_later(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog9-XXXXXX", NULL);
    g_autoptr(GString) body = g_string_new(NULL);
    g_autoptr(ClawtEventLog) log = clawt_event_log_new(dir, 30);
    g_autoptr(GPtrArray) events = NULL;

    add_line(body, "chief", 1, 10);
    add_line(body, "chief", 2, 10);
    g_string_truncate(body, body->len - 20);
    write_day(dir, "2026-01-01", body);

    events = clawt_event_log_read(log, "chief", 10);

    g_assert_cmpuint(events->len, ==, 1);
    g_assert_cmpint(clawt_event_get_timestamp(g_ptr_array_index(events, 0)),
                    ==, 1);

    clawt_test_remove_tree(dir);
}

/* A subject JSON writes differently is still found. */
static void
test_a_subject_json_escapes_is_found(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog10-XXXXXX", NULL);
    g_autoptr(ClawtEventLog) log = clawt_event_log_new(dir, 30);
    g_autoptr(ClawtEvent) event = clawt_event_new("message", "a \"b\" \\c");
    g_autoptr(GPtrArray) events = NULL;
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_event_log_append(log, event, &error));
    g_assert_no_error(error);
    events = clawt_event_log_read(log, "a \"b\" \\c", 10);
    g_assert_cmpuint(events->len, ==, 1);

    clawt_test_remove_tree(dir);
}

/*
 * The window, across midnight UTC.
 *
 * Files are named by the UTC day of the event, so the day the window
 * begins in is read whatever the local zone calls it, and the one before
 * is not.  The oldest file holds a line whose time is inside the window,
 * where no daemon would file it: a reader that opened it would return it.
 */
static void
test_a_window_opens_no_day_that_ended_before_it(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog11-XXXXXX", NULL);
    g_autoptr(ClawtEventLog) log = clawt_event_log_new(dir, 30);
    g_autoptr(GDateTime) midnight = g_date_time_new_utc(2026, 1, 2, 0, 0, 0);
    gint64 at = g_date_time_to_unix(midnight) * G_USEC_PER_SEC;
    g_autoptr(GString) body = g_string_new(NULL);
    g_autoptr(GPtrArray) before = NULL;
    g_autoptr(GPtrArray) after = NULL;
    g_autoptr(GPtrArray) all = NULL;

    add_line(body, "chief", at + 50, 0);
    write_day(dir, "2025-12-31", body);

    g_string_assign(body, "");
    add_line(body, "chief", at - 2, 0);
    add_line(body, "chief", at - 1, 0);
    write_day(dir, "2026-01-01", body);

    g_string_assign(body, "");
    add_line(body, "chief", at, 0);
    add_line(body, "chief", at + 1, 0);
    write_day(dir, "2026-01-02", body);

    /* From the last microsecond but one of the first: both days. */
    before = clawt_event_log_read_since(log, "chief", at - 2, 0, NULL);
    g_assert_cmpuint(before->len, ==, 3);
    g_assert_cmpint(clawt_event_get_timestamp(g_ptr_array_index(before, 0)),
                    ==, at - 1);
    g_assert_cmpint(clawt_event_get_timestamp(g_ptr_array_index(before, 2)),
                    ==, at + 1);

    /* After midnight: the second alone, and not the instant itself. */
    after = clawt_event_log_read_since(log, "chief", at, 0, NULL);
    g_assert_cmpuint(after->len, ==, 1);
    g_assert_cmpint(clawt_event_get_timestamp(g_ptr_array_index(after, 0)),
                    ==, at + 1);

    /* No window: every day kept. */
    all = clawt_event_log_read_since(log, "chief", 0, 0, NULL);
    g_assert_cmpuint(all->len, ==, 5);

    clawt_test_remove_tree(dir);
}

/* A clock set back a little does not hide what was logged before it. */
static void
test_a_window_survives_a_clock_set_back(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog12-XXXXXX", NULL);
    g_autoptr(ClawtEventLog) log = clawt_event_log_new(dir, 30);
    g_autoptr(GDateTime) noon = g_date_time_new_utc(2026, 1, 1, 12, 0, 0);
    gint64 at = g_date_time_to_unix(noon) * G_USEC_PER_SEC;
    g_autoptr(GString) body = g_string_new(NULL);
    g_autoptr(GPtrArray) events = NULL;

    add_line(body, "chief", at + 10, 0);
    /* Ten minutes back, and enough of it to fill a chunk of its own. */
    add_line(body, "chief", at - 600 * G_USEC_PER_SEC, 70000);
    write_day(dir, "2026-01-01", body);

    events = clawt_event_log_read_since(log, "chief", at, 0, NULL);
    g_assert_cmpuint(events->len, ==, 1);

    clawt_test_remove_tree(dir);
}

/*
 * What is about an agent: its own events, and those naming it in an
 * `agent` detail.  A routine's or a task's event has its own id for a
 * subject, so a reader that asked by subject never saw one (#1001).
 */
static void
test_about_an_agent_is_more_than_its_subject(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-evlog13-XXXXXX", NULL);
    g_autoptr(ClawtEventLog) log = clawt_event_log_new(dir, 30);
    g_autoptr(ClawtEvent) own = clawt_event_new("agent.state", "chief");
    g_autoptr(ClawtEvent) named = clawt_event_new("routine.turned_off", "standup");
    g_autoptr(ClawtEvent) others = clawt_event_new("routine.turned_off", "chief2");
    g_autoptr(GPtrArray) about = NULL;
    g_autoptr(GPtrArray) all = NULL;
    g_autoptr(GPtrArray) subject = NULL;

    clawt_event_set_detail(named, "agent", "chief");
    clawt_event_set_detail(others, "agent", "chief2");
    /* the word elsewhere in a line is not the agent */
    clawt_event_set_detail(others, "detail", "chief");
    g_assert_true(clawt_event_log_append(log, own, NULL));
    g_assert_true(clawt_event_log_append(log, named, NULL));
    g_assert_true(clawt_event_log_append(log, others, NULL));

    about = clawt_event_log_read_about(log, "chief", 0, 0, NULL);
    g_assert_cmpuint(about->len, ==, 2);
    g_assert_cmpstr(clawt_event_get_subject(g_ptr_array_index(about, 1)), ==,
                    "standup");

    all = clawt_event_log_read_about(log, NULL, 0, 0, NULL);
    g_assert_cmpuint(all->len, ==, 3);

    /* and a read by subject is what it was */
    subject = clawt_event_log_read_since(log, "chief", 0, 0, NULL);
    g_assert_cmpuint(subject->len, ==, 1);

    clawt_test_remove_tree(dir);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/event-log/limited-read-is-newest-and-in-order",
                    test_a_limited_read_is_the_newest_and_in_order);
    g_test_add_func("/event-log/limit-past-the-end",
                    test_a_limit_past_the_end_returns_everything);
    g_test_add_func("/event-log/no-limit-reads-everything",
                    test_no_limit_reads_everything);
    g_test_add_func("/event-log/subject-filter-compares-parsed",
                    test_the_subject_filter_still_compares_the_parsed_field);
    g_test_add_func("/event-log/malformed-line-skipped",
                    test_a_malformed_line_does_not_lose_the_file);
    g_test_add_func("/event-log/lines-across-a-chunk",
                    test_lines_across_a_chunk_are_whole_and_in_order);
    g_test_add_func("/event-log/line-past-the-cap",
                    test_a_line_past_the_cap_costs_only_itself);
    g_test_add_func("/event-log/line-still-being-written",
                    test_a_line_still_being_written_is_left_for_later);
    g_test_add_func("/event-log/escaped-subject",
                    test_a_subject_json_escapes_is_found);
    g_test_add_func("/event-log/window-across-midnight",
                    test_a_window_opens_no_day_that_ended_before_it);
    g_test_add_func("/event-log/about-an-agent",
                    test_about_an_agent_is_more_than_its_subject);
    g_test_add_func("/event-log/window-clock-set-back",
                    test_a_window_survives_a_clock_set_back);
    g_test_add_func("/event-log/limited-read-stops-early",
                    test_a_limited_read_does_not_parse_the_whole_history);

    return g_test_run();
}
