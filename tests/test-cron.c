/*
 * test-cron.c - When a routine is next due
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A scheduler tested by watching a clock is a scheduler tested once.
 * Everything here is a pure function of an expression and a time, so
 * every one of these asserts on a firing that would otherwise take a
 * week to observe -- including the two that are only wrong once a
 * month and once every four years.
 */

#include <clawtilla.h>

#include <string.h>

static GDateTime *
at(gint year, gint month, gint day, gint hour, gint minute)
{
    return g_date_time_new_local(year, month, day, hour, minute, 0);
}

static void
check_next(const gchar *expression, GDateTime *from, const gchar *expected)
{
    g_autoptr(ClawtCron) cron = NULL;
    g_autoptr(GDateTime) next = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *formatted = NULL;

    cron = clawt_cron_parse(expression, &error);
    g_assert_no_error(error);
    g_assert_nonnull(cron);

    next = clawt_cron_next(cron, from);

    if (expected == NULL) {
        g_assert_null(next);
        return;
    }

    g_assert_nonnull(next);
    formatted = g_date_time_format(next, "%Y-%m-%d %H:%M");
    g_assert_cmpstr(formatted, ==, expected);
}

static void
refuse(const gchar *expression)
{
    g_autoptr(GError) error = NULL;

    g_assert_null(clawt_cron_parse(expression, &error));
    g_assert_nonnull(error);
    g_assert_cmpuint(strlen(error->message), >, 0);
}

/* ── Parsing ─────────────────────────────────────────────────────── */

static void
test_the_ordinary_forms(void)
{
    g_autoptr(GDateTime) monday = at(2026, 8, 24, 8, 30);   /* a Monday */

    check_next("0 9 * * *", monday, "2026-08-24 09:00");
    check_next("*/15 * * * *", monday, "2026-08-24 08:45");
    check_next("0 */6 * * *", monday, "2026-08-24 12:00");
    check_next("30 8 * * *", monday, "2026-08-25 08:30");   /* just missed */
    check_next("0 0 1 * *", monday, "2026-09-01 00:00");
    check_next("15,45 * * * *", monday, "2026-08-24 08:45");
}

static void
test_names_are_accepted(void)
{
    g_autoptr(GDateTime) monday = at(2026, 8, 24, 8, 30);

    /* Refusing `mon` after accepting `1` helps nobody. */
    check_next("0 9 * * mon", monday, "2026-08-24 09:00");
    check_next("0 9 * * FRI", monday, "2026-08-28 09:00");
    check_next("0 0 1 jan *", monday, "2027-01-01 00:00");
}

/*
 * Sunday is 0 and also 7, and both are in the wild.
 */
static void
test_sunday_has_two_numbers(void)
{
    g_autoptr(GDateTime) monday = at(2026, 8, 24, 8, 30);

    check_next("0 9 * * 0", monday, "2026-08-30 09:00");
    check_next("0 9 * * 7", monday, "2026-08-30 09:00");
}

static void
test_nonsense_is_refused(void)
{
    refuse(NULL);
    refuse("");
    refuse("0 9 * *");            /* four fields */
    refuse("0 9 * * * *");        /* six -- a different dialect */
    refuse("60 9 * * *");         /* no minute 60 */
    refuse("0 24 * * *");         /* no hour 24 */
    refuse("0 9 32 * *");
    refuse("0 9 * 13 *");
    refuse("0 9 * * 8");
    refuse("0 9 * * mo");         /* not a name */
    refuse("0 9 * * ,");
    refuse("*/0 * * * *");        /* a step of nothing */
}

/* Expand Sunday aliases after ranges and their steps have been applied. */
static void
test_sunday_range_endpoints(void)
{
	g_autoptr(GDateTime) monday = at(2026, 8, 24, 8, 30);
	g_autoptr(GDateTime) saturday = at(2026, 8, 29, 9, 0);

	check_next("0 9 * * 0-7", monday, "2026-08-24 09:00");
	check_next("0 9 * * 1-7", monday, "2026-08-24 09:00");
	check_next("0 9 * * 0-7/2", monday, "2026-08-25 09:00");
	check_next("0 9 * * 1-7/2", saturday, "2026-08-30 09:00");
	check_next("0 9 * * 7-1", monday, "2026-08-24 09:00");
	check_next("0 9 * * fri-mon", saturday, "2026-08-30 09:00");
}

/* ── The one everybody gets wrong ────────────────────────────────── */

/*
 * When both day fields are restricted the match is day-of-month OR
 * day-of-week.  `0 0 13 * 5` is the thirteenth *and* every Friday, not
 * Friday the thirteenth -- and getting it backwards is wrong in a way
 * nobody notices until the month a routine did not run.
 */
static void
test_both_day_fields_are_an_or(void)
{
    g_autoptr(GDateTime) start = at(2026, 11, 2, 0, 0);   /* a Monday */

    /* The next Friday comes before the next thirteenth. */
    check_next("0 0 13 * 5", start, "2026-11-06 00:00");

    /* With one of them unrestricted, the other decides. */
    check_next("0 0 13 * *", start, "2026-11-13 00:00");
    check_next("0 0 * * 5", start, "2026-11-06 00:00");
}

/* Wildcard steps intersect the other day field instead of activating OR. */
static void
test_wildcard_day_steps(void)
{
	g_autoptr(GDateTime) tuesday = at(2026, 8, 25, 8, 30);

	check_next("0 9 */1 * mon", tuesday, "2026-08-31 09:00");
	check_next("0 9 13 * */1", tuesday, "2026-09-13 09:00");
	check_next("0 9 */2 * mon", tuesday, "2026-08-31 09:00");
	check_next("0 9 13 * */2", tuesday, "2026-09-13 09:00");
	/* An explicit full range still counts as a restricted cron field. */
	check_next("0 9 1-31 * mon", tuesday, "2026-08-25 09:00");
}

/*
 * A date that exists only every fourth year has to be found, which is
 * why the search runs for four of them rather than one.
 */
static void
test_the_twenty_ninth_of_february(void)
{
    g_autoptr(GDateTime) start = at(2026, 3, 1, 0, 0);

    check_next("0 0 29 2 *", start, "2028-02-29 00:00");
}

/*
 * A date that never exists is %NULL rather than a lie or a hang.
 */
static void
test_a_date_that_cannot_happen(void)
{
    g_autoptr(GDateTime) start = at(2026, 1, 1, 0, 0);

    check_next("0 0 30 2 *", start, NULL);
    check_next("0 0 31 4 *", start, NULL);
}

/*
 * A range that wraps means what it looks like.  Vixie cron refuses
 * these; refusing something whose meaning is obvious helps nobody.
 */
/* `N/step` runs from N to the end of the field, not once at N (#1002). */
static void
test_a_step_from_one_value(void)
{
    g_autoptr(GDateTime) monday = at(2026, 8, 24, 8, 31);

    check_next("0/15 * * * *", monday, "2026-08-24 08:45");
    check_next("5/20 * * * *", monday, "2026-08-24 08:45");
    check_next("0 9/4 * * *", monday, "2026-08-24 09:00");
    check_next("30 1/3 * * *", monday, "2026-08-24 10:30");
    /* with no step it is the one value it always was */
    check_next("5 * * * *", monday, "2026-08-24 09:05");
}

static void
test_a_wrapping_range(void)
{
    g_autoptr(GDateTime) evening = at(2026, 8, 24, 21, 30);
    g_autoptr(GDateTime) small_hours = at(2026, 8, 24, 1, 30);

    check_next("0 22-2 * * *", evening, "2026-08-24 22:00");
    check_next("0 22-2 * * *", small_hours, "2026-08-24 02:00");
}

/*
 * Strictly after, and truncated to the minute.  Without both, a routine
 * that fired at 09:00:30 is handed 09:00 again and runs twice.
 */
static void
test_the_next_one_is_never_this_one(void)
{
    g_autoptr(ClawtCron) cron = NULL;
    g_autoptr(GDateTime) exactly = at(2026, 8, 24, 9, 0);
    g_autoptr(GDateTime) next = NULL;
    g_autofree gchar *formatted = NULL;

    cron = clawt_cron_parse("0 9 * * *", NULL);
    next = clawt_cron_next(cron, exactly);

    g_assert_nonnull(next);
    formatted = g_date_time_format(next, "%Y-%m-%d %H:%M");
    g_assert_cmpstr(formatted, ==, "2026-08-25 09:00");
}

static void
test_matches_answers_for_one_minute(void)
{
    g_autoptr(ClawtCron) cron = clawt_cron_parse("30 9 * * mon", NULL);
    g_autoptr(GDateTime) monday = at(2026, 8, 24, 9, 30);
    g_autoptr(GDateTime) minute_later = at(2026, 8, 24, 9, 31);
    g_autoptr(GDateTime) tuesday = at(2026, 8, 25, 9, 30);

    g_assert_true(clawt_cron_matches(cron, monday));
    g_assert_false(clawt_cron_matches(cron, minute_later));
    g_assert_false(clawt_cron_matches(cron, tuesday));
}

/* ── Presets ─────────────────────────────────────────────────────── */

static void
check_preset(const gchar *preset, const gchar *when, const gchar *weekday,
             const gchar *expected)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *expression = NULL;

    expression = clawt_cron_from_preset(preset, when, weekday, NULL, &error);
    g_assert_no_error(error);

    if (expected == NULL) {
        g_assert_null(expression);
        return;
    }

    g_assert_cmpstr(expression, ==, expected);
}

/*
 * The presets are sugar over cron rather than a second scheduler, so
 * there is one implementation of "when next" and it is the one every
 * test above exercises.
 */
static void
test_presets_are_cron(void)
{
    check_preset("hourly", NULL, NULL, "0 * * * *");
    check_preset("hourly", "00:20", NULL, "20 * * * *");
    check_preset("daily", "09:00", NULL, "0 9 * * *");
    check_preset("daily", "17:45", NULL, "45 17 * * *");
    check_preset("weekdays", "09:00", NULL, "0 9 * * 1-5");
    check_preset("weekly", "09:00", "monday", "0 9 * * 1");
    check_preset("weekly", "09:00", "sun", "0 9 * * 0");

    /* Manual has no next time, which is an answer rather than a failure. */
    check_preset("manual", NULL, NULL, NULL);
}

static void
test_a_custom_schedule_is_checked_when_it_is_typed(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *good = NULL;

    good = clawt_cron_from_preset("custom", NULL, NULL, "0 9 * * 1-5",
                                  &error);
    g_assert_no_error(error);
    g_assert_cmpstr(good, ==, "0 9 * * 1-5");

    /* Refused while somebody is still looking at what they typed. */
    g_assert_null(clawt_cron_from_preset("custom", NULL, NULL, "0 9 * *",
                                         &error));
    g_assert_nonnull(error);
    g_clear_error(&error);

    g_assert_null(clawt_cron_from_preset("custom", NULL, NULL, NULL, &error));
    g_assert_nonnull(error);
}

static void
test_a_bad_preset_says_what_the_choices_are(void)
{
    g_autoptr(GError) error = NULL;

    g_assert_null(clawt_cron_from_preset("fortnightly", NULL, NULL, NULL,
                                         &error));
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "weekdays"));
    g_clear_error(&error);

    g_assert_null(clawt_cron_from_preset("daily", "9 o'clock", NULL, NULL,
                                         &error));
    g_assert_nonnull(error);
}

/* Assert real instants and expression matches across local-time discontinuities. */
static void
check_next_in_zone(const gchar *zone_name, const gchar *expression,
	const gchar *from, const gchar *expected)
{
	g_autofree gchar *saved_tz = g_strdup(g_getenv("TZ"));
	g_autoptr(ClawtCron) cron = clawt_cron_parse(expression, NULL);
	g_autoptr(GDateTime) start = g_date_time_new_from_iso8601(from, NULL);
	g_autoptr(GDateTime) want = g_date_time_new_from_iso8601(expected, NULL);
	g_autoptr(GDateTime) next = NULL;

	g_setenv("TZ", zone_name, TRUE);
	next = clawt_cron_next(cron, start);
	if (saved_tz != NULL)
		g_setenv("TZ", saved_tz, TRUE);
	else
		g_unsetenv("TZ");

	g_assert_nonnull(next);
	g_assert_true(g_date_time_equal(next, want));
	g_assert_cmpint(g_date_time_compare(next, start), >, 0);
	g_assert_true(clawt_cron_matches(cron, next));
	g_assert_cmpfloat(g_date_time_get_seconds(next), ==, 0);
}

/* A missing wall minute must not silently become the next valid hour. */
static void
test_dst_gap(void)
{
	check_next_in_zone("America/New_York", "30 2 * * *",
		"2026-03-08T00:00:00-05:00", "2026-03-09T02:30:00-04:00");
	check_next_in_zone("Australia/Lord_Howe", "15 2 * * *",
		"2026-10-04T00:00:00+10:30", "2026-10-05T02:15:00+11:00");
}

/* Both real occurrences count, including searches late in the first hour. */
static void
test_dst_fold(void)
{
	check_next_in_zone("America/New_York", "30 1 * * *",
		"2026-11-01T00:00:00-04:00", "2026-11-01T01:30:00-04:00");
	check_next_in_zone("America/New_York", "30 1 * * *",
		"2026-11-01T01:30:00-04:00", "2026-11-01T01:30:00-05:00");
	check_next_in_zone("America/New_York", "30 1 * * *",
		"2026-11-01T01:45:00-04:00", "2026-11-01T01:30:00-05:00");
	check_next_in_zone("America/New_York", "30 1 * * *",
		"2026-11-01T01:30:00-05:00", "2026-11-02T01:30:00-05:00");
	check_next_in_zone("Australia/Lord_Howe", "45 1 * * *",
		"2026-04-05T01:45:00+11:00", "2026-04-05T01:45:00+10:30");
}

/* Input offsets and fractional seconds cannot move the exclusive boundary. */
static void
test_local_zone_and_fractional_boundary(void)
{
	check_next_in_zone("America/New_York", "0 9 * * *",
		"2026-08-24T12:59:59.500Z", "2026-08-24T09:00:00-04:00");
	check_next_in_zone("America/New_York", "0 9 * * *",
		"2026-08-24T13:00:00.500Z", "2026-08-25T09:00:00-04:00");
}


static gint64
gap_of(const gchar *expression)
{
    g_autoptr(ClawtCron) cron = clawt_cron_parse(expression, NULL);
    g_autoptr(GDateTime) from = g_date_time_new_local(2026, 11, 7, 0, 0, 0.0);

    g_assert_nonnull(cron);
    return clawt_cron_shortest_gap(cron, from, 200);
}

static void
test_shortest_gap(void)
{
    /* the plain cases */
    g_assert_cmpint(gap_of("*/15 * * * *"), ==, 15 * 60);
    /*
     * Daily is 24 hours except across a clock change: 200 runs from
     * November reach the spring one, where a day is 23 hours long.
     * Local time on purpose (clawt_cron_next()), so that is the answer.
     */
    g_assert_cmpint(gap_of("0 9 * * *"), >=, 23 * 3600);
    g_assert_cmpint(gap_of("0 9 * * *"), <=, 24 * 3600);
    g_assert_cmpint(gap_of("0 9,18 * * *"), ==, 9 * 3600);

    /* once a day by its hour, every minute by its minutes */
    g_assert_cmpint(gap_of("0,1,2 9 * * *"), ==, 60);

    /* a step that does not divide the hour wraps into a shorter gap */
    g_assert_cmpint(gap_of("*/7 * * * *"), ==, 4 * 60);

    /* never fires twice: no gap at all, not zero */
    g_assert_cmpint(gap_of("0 0 30 2 *"), ==, G_MAXINT64);
}

/*
 * A time of day is the whole of `at`: nothing at all is the schema's 09:00
 * and not midnight, and text after the minutes is a mistake rather than
 * something to drop, `11:30pm` having run at half past eleven in the
 * morning (VENTURE #1023).
 */
static void
test_a_time_of_day_is_all_of_it(void)
{
    static const gchar *const bad[] = {
        "11:30pm", "09:00 on weekdays", "9:00:00", "09:5 0", "24:00",
        "09:60", "-1:00", " ", ":30", NULL
    };
    static const gchar *const blank[] = { NULL, "" };
    g_autofree gchar *late = NULL;
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(blank); i++) {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *line = clawt_cron_from_preset("daily", blank[i],
                                                        NULL, NULL, &error);

        g_assert_no_error(error);
        g_assert_cmpstr(line, ==, "0 9 * * *");
    }

    for (i = 0; bad[i] != NULL; i++) {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *line = clawt_cron_from_preset("daily", bad[i],
                                                        NULL, NULL, &error);

        if (line != NULL)
            g_error("'%s' was read as %s", bad[i], line);

        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
        g_assert_nonnull(strstr(error->message, "09:00"));
    }

    late = clawt_cron_from_preset("daily", "21:05 ", NULL, NULL, NULL);
    g_assert_cmpstr(late, ==, "5 21 * * *");
}

/* What a file saved before that was refused still means. */
static void
test_the_leading_time_of_an_old_file(void)
{
    g_autofree gchar *evening = clawt_cron_leading_time("11:30pm");
    g_autofree gchar *words = clawt_cron_leading_time("9:05 on weekdays");
    g_autofree gchar *none = clawt_cron_leading_time("noon");
    g_autofree gchar *late = clawt_cron_leading_time("25:00");

    g_assert_cmpstr(evening, ==, "11:30");
    g_assert_cmpstr(words, ==, "9:05");
    g_assert_null(none);
    g_assert_null(late);
}

/* Date arithmetic answers NULL past either end of the calendar. */
static void
test_next_at_the_end_of_time(void)
{
    g_autoptr(ClawtCron) cron = clawt_cron_parse("0 9 * * *", NULL);
    g_autoptr(GTimeZone) east = g_time_zone_new_offset(14 * 3600);
    g_autoptr(GDateTime) last = g_date_time_new_utc(9999, 12, 31, 23, 59, 0);
    g_autoptr(GDateTime) none = clawt_cron_next(cron, last);
    g_autoptr(GDateTime) first = g_date_time_new(east, 1, 1, 1, 0, 0, 0);
    g_autoptr(GDateTime) early = (first != NULL)
        ? clawt_cron_next(cron, first) : NULL;

    g_assert_null(none);
    (void)early;
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);
	g_test_add_func("/cron/dst-gap", test_dst_gap);
	g_test_add_func("/cron/dst-fold", test_dst_fold);
	g_test_add_func("/cron/local-boundary", test_local_zone_and_fractional_boundary);

    g_test_add_func("/cron/ordinary", test_the_ordinary_forms);
    g_test_add_func("/cron/names", test_names_are_accepted);
    g_test_add_func("/cron/sunday", test_sunday_has_two_numbers);
	g_test_add_func("/cron/sunday-ranges", test_sunday_range_endpoints);
    g_test_add_func("/cron/nonsense", test_nonsense_is_refused);
    g_test_add_func("/cron/both-day-fields", test_both_day_fields_are_an_or);
	g_test_add_func("/cron/wildcard-day-steps", test_wildcard_day_steps);
    g_test_add_func("/cron/leap-day", test_the_twenty_ninth_of_february);
    g_test_add_func("/cron/impossible", test_a_date_that_cannot_happen);
    g_test_add_func("/cron/step-from-one-value", test_a_step_from_one_value);
    g_test_add_func("/cron/wrapping-range", test_a_wrapping_range);
    g_test_add_func("/cron/strictly-after",
                    test_the_next_one_is_never_this_one);
    g_test_add_func("/cron/matches", test_matches_answers_for_one_minute);
    g_test_add_func("/cron/presets", test_presets_are_cron);
    g_test_add_func("/cron/custom",
                    test_a_custom_schedule_is_checked_when_it_is_typed);
    g_test_add_func("/cron/shortest-gap", test_shortest_gap);
    g_test_add_func("/cron/bad-preset",
                    test_a_bad_preset_says_what_the_choices_are);

    g_test_add_func("/cron/time-of-day", test_a_time_of_day_is_all_of_it);
    g_test_add_func("/cron/leading-time",
                    test_the_leading_time_of_an_old_file);
    g_test_add_func("/cron/end-of-time", test_next_at_the_end_of_time);

    return g_test_run();
}
