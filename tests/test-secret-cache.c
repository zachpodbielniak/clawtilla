/*
 * test-secret-cache.c - A secret is never waited for on the loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The rules every reader of a `command:` secret gets from one place: the
 * program runs beside the loop, one run answers everybody waiting, a
 * failure keeps what last worked and says so, and nothing is ever read as
 * an empty secret.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "config/clawt-secret-cache-private.h"

#include <glib/gstdio.h>
#include <string.h>

typedef struct {
    gchar            *dir;
    gchar            *value;     /* what the program prints; none fails it */
    gchar            *release;   /* it waits for this, five seconds */
    gchar            *runs;      /* a line for each run */
    ClawtConfig      *config;
    ClawtSecretRef   *ref;
    ClawtSecretCache *cache;
    guint             warnings;
    guint             handler;
    GLogLevelFlags    fatal;
} Fixture;

static void
count_warning(const gchar *domain, GLogLevelFlags level, const gchar *message,
              gpointer user_data)
{
    Fixture *fixture = user_data;

    (void)domain;
    (void)level;
    g_test_message("%s", message);
    g_assert_null(strstr(message, "s3cret"));
    fixture->warnings++;
}

static void
setup(Fixture *fixture)
{
    g_autofree gchar *script = NULL;
    g_autofree gchar *text = NULL;

    fixture->dir = g_dir_make_tmp("clawt-secret-XXXXXX", NULL);
    fixture->value = g_build_filename(fixture->dir, "value", NULL);
    fixture->release = g_build_filename(fixture->dir, "release", NULL);
    fixture->runs = g_build_filename(fixture->dir, "runs", NULL);
    script = g_build_filename(fixture->dir, "secret", NULL);
    text = g_strdup_printf(
        "#!/bin/sh\necho run >> '%s'\ni=0\n"
        "while [ ! -e '%s' ]; do\n"
        "    [ $i -lt 50 ] || exit 1\n"
        "    sleep 0.1; i=$((i + 1))\ndone\n"
        "cat '%s'\n", fixture->runs, fixture->release, fixture->value);
    g_assert_true(g_file_set_contents(script, text, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0755), ==, 0);

    fixture->config = clawt_config_load_from_string("agents: []\n", NULL);
    g_assert_nonnull(fixture->config);
    fixture->ref = clawt_secret_ref_new(CLAWT_SECRET_BACKEND_COMMAND, script);
    fixture->cache = clawt_secret_cache_new();
    clawt_secret_cache_set_config(fixture->cache, fixture->config);

    fixture->fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    fixture->handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_WARNING,
                                         count_warning, fixture);
}

static void
teardown(Fixture *fixture)
{
    g_log_remove_handler("Clawtilla", fixture->handler);
    g_log_set_always_fatal(fixture->fatal);
    g_clear_object(&fixture->cache);
    g_clear_object(&fixture->config);
    clawt_secret_ref_free(fixture->ref);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
    g_free(fixture->value);
    g_free(fixture->release);
    g_free(fixture->runs);
}

static void
put(const gchar *path, const gchar *text)
{
    g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static guint
runs(Fixture *fixture)
{
    g_autofree gchar *text = NULL;

    if (!g_file_get_contents(fixture->runs, &text, NULL, NULL))
        return 0;
    return (guint)(strlen(text) / strlen("run\n"));
}

typedef struct {
    Fixture  *fixture;
    guint     calls;
    gboolean  ready;
    gchar    *value;
    GError   *error;
} Answer;

static void
on_answer(ClawtSecretCache *cache, gpointer user_data)
{
    Answer *answer = user_data;

    answer->calls++;
    answer->ready = clawt_secret_cache_is_ready(cache, answer->fixture->ref);
    g_free(answer->value);
    g_clear_error(&answer->error);
    answer->value = clawt_secret_cache_read(cache, answer->fixture->ref,
                                            "a test", &answer->error);
}

static void
answer_clear(Answer *answer)
{
    g_free(answer->value);
    g_clear_error(&answer->error);
}

static gboolean
on_watchdog(gpointer data)
{
    (void)data;
    g_error("the secret was never answered");
    return G_SOURCE_REMOVE;
}

static void
wait_for(Answer *answer, guint calls)
{
    guint watchdog = g_timeout_add_seconds(30, on_watchdog, NULL);

    while (answer->calls < calls)
        g_main_context_iteration(NULL, TRUE);
    g_source_remove(watchdog);
}

static void
ask(Fixture *fixture, Answer *answer)
{
    answer->fixture = fixture;
    clawt_secret_cache_ask(fixture->cache, fixture->ref, "a test", on_answer,
                           answer);
}

static gboolean
let_it_answer(gpointer release)
{
    put(release, "");
    return G_SOURCE_REMOVE;
}

/*
 * Two ask while the program waits for something this very loop has to do:
 * both are answered, by one run, and a minute's worth of readers after
 * them run nothing.
 */
static void
test_one_run_beside_the_loop(void)
{
    Fixture fixture = { 0 };
    Answer first = { 0 };
    Answer second = { 0 };
    Answer third = { 0 };
    g_autoptr(GError) error = NULL;

    setup(&fixture);
    put(fixture.value, "s3cret\n");

    g_assert_false(clawt_secret_cache_is_ready(fixture.cache, fixture.ref));
    ask(&fixture, &first);
    ask(&fixture, &second);
    g_assert_cmpuint(first.calls, ==, 0);
    g_assert_true(clawt_secret_cache_is_asking(fixture.cache, fixture.ref));

    /* No value yet is an error, not an empty secret. */
    g_assert_null(clawt_secret_cache_read(fixture.cache, fixture.ref,
                                          "a test", &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET);

    g_timeout_add(300, let_it_answer, fixture.release);
    wait_for(&first, 1);
    wait_for(&second, 1);
    g_assert_cmpstr(first.value, ==, "s3cret");
    g_assert_cmpstr(second.value, ==, "s3cret");
    g_assert_true(first.ready);

    ask(&fixture, &third);
    g_assert_cmpuint(third.calls, ==, 1);
    g_assert_cmpstr(third.value, ==, "s3cret");
    g_assert_cmpuint(runs(&fixture), ==, 1);
    g_assert_cmpuint(fixture.warnings, ==, 0);

    answer_clear(&first);
    answer_clear(&second);
    answer_clear(&third);
    teardown(&fixture);
}

/* Nothing first, then a value, then a failure that keeps it, then a new one. */
static void
test_a_failure_keeps_what_worked(void)
{
    Fixture fixture = { 0 };
    Answer answer = { 0 };

    setup(&fixture);
    put(fixture.release, "");

    ask(&fixture, &answer);
    wait_for(&answer, 1);
    g_assert_null(answer.value);
    g_assert_error(answer.error, CLAWT_ERROR, CLAWT_ERROR_SECRET);
    /* Ready while it is handed out, or whoever asked would ask for ever. */
    g_assert_true(answer.ready);
    g_assert_cmpuint(fixture.warnings, ==, 1);

    /* And left alone for a moment: a burst does not run it once each. */
    put(fixture.value, "s3cret\n");
    ask(&fixture, &answer);
    g_assert_cmpuint(answer.calls, ==, 2);
    g_assert_null(answer.value);
    g_assert_cmpuint(runs(&fixture), ==, 1);

    clawt_secret_cache_test_age(fixture.cache, 15 * G_USEC_PER_SEC);
    g_assert_false(clawt_secret_cache_is_ready(fixture.cache, fixture.ref));
    answer.calls = 1;
    ask(&fixture, &answer);
    wait_for(&answer, 2);
    g_assert_cmpstr(answer.value, ==, "s3cret");

    g_assert_cmpint(g_unlink(fixture.value), ==, 0);
    clawt_secret_cache_expire(fixture.cache);
    ask(&fixture, &answer);
    wait_for(&answer, 3);
    g_assert_cmpstr(answer.value, ==, "s3cret");
    g_assert_cmpuint(fixture.warnings, ==, 2);
    g_assert_false(clawt_secret_cache_is_current(fixture.cache, fixture.ref));

    put(fixture.value, "another\n");
    clawt_secret_cache_test_age(fixture.cache, 15 * G_USEC_PER_SEC);
    ask(&fixture, &answer);
    wait_for(&answer, 4);
    g_assert_cmpstr(answer.value, ==, "another");

    answer_clear(&answer);
    teardown(&fixture);
}

/*
 * Refreshed while its program runs, it runs once more: what is running
 * began before whatever changed, and its answer is not the one wanted.
 */
static void
test_a_refresh_under_way_runs_again(void)
{
    Fixture fixture = { 0 };
    Answer answer = { 0 };
    g_autoptr(GHashTable) none = g_hash_table_new(g_str_hash, g_str_equal);

    setup(&fixture);
    put(fixture.value, "s3cret\n");
    ask(&fixture, &answer);
    clawt_secret_cache_refresh(fixture.cache, fixture.ref, "a test");
    /* Nor is one being asked for forgotten: its answer has to find it. */
    clawt_secret_cache_keep(fixture.cache, none);
    g_timeout_add(100, let_it_answer, fixture.release);
    wait_for(&answer, 1);
    g_assert_cmpstr(answer.value, ==, "s3cret");
    g_assert_cmpuint(runs(&fixture), ==, 2);

    /* It has been handed out, so it goes: nothing names it. */
    g_assert_false(clawt_secret_cache_is_current(fixture.cache, fixture.ref));

    answer_clear(&answer);
    teardown(&fixture);
}

/* A file is read where it is asked for, each time, and kept the same way. */
static void
test_a_file_is_read_at_once(void)
{
    Fixture fixture = { 0 };
    Answer answer = { 0 };

    setup(&fixture);
    clawt_secret_ref_free(fixture.ref);
    fixture.ref = clawt_secret_ref_new(CLAWT_SECRET_BACKEND_FILE,
                                       fixture.value);
    put(fixture.value, "s3cret\n");
    g_assert_cmpint(g_chmod(fixture.value, 0600), ==, 0);

    g_assert_true(clawt_secret_cache_is_ready(fixture.cache, fixture.ref));
    ask(&fixture, &answer);
    g_assert_cmpuint(answer.calls, ==, 1);
    g_assert_cmpstr(answer.value, ==, "s3cret");

    g_assert_cmpint(g_unlink(fixture.value), ==, 0);
    ask(&fixture, &answer);
    ask(&fixture, &answer);
    g_assert_cmpstr(answer.value, ==, "s3cret");
    /* Once for the episode, not at every use. */
    g_assert_cmpuint(fixture.warnings, ==, 1);

    answer_clear(&answer);
    teardown(&fixture);
}

/*
 * How long a secret that was taken away goes on being used.  A file that
 * is missing or empty, or a program that answers with nothing, is gone at
 * the reload somebody asked for; a program that fails may be locked, and
 * is bridged for a day.  Emptying one never replaces it with "".
 */
static void
test_taken_away(void)
{
    static const struct {
        const gchar *what;
        gboolean     program;
        const gchar *leaves;     /* NULL: no file at all */
        gboolean     reload;
        guint        hours;
        const gchar *value;
    } ways[] = {
        { "file gone",            FALSE, NULL, FALSE, 0,  "s3cret" },
        { "file gone, a day",     FALSE, NULL, FALSE, 24, NULL },
        { "file gone, reload",    FALSE, NULL, TRUE,  0,  NULL },
        { "file empty",           FALSE, "\n", FALSE, 0,  "s3cret" },
        { "file empty, reload",   FALSE, "\n", TRUE,  0,  NULL },
        { "program locked, reload", TRUE, NULL, TRUE, 0,  "s3cret" },
        { "program locked, a day", TRUE, NULL, TRUE,  24, NULL },
        { "program empty",        TRUE,  "\n", FALSE, 0,  "s3cret" },
        { "program empty, reload", TRUE, "\n", TRUE,  0,  NULL }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(ways); i++) {
        Fixture fixture = { 0 };
        Answer answer = { 0 };

        g_test_message("%s", ways[i].what);
        setup(&fixture);
        put(fixture.release, "");
        put(fixture.value, "s3cret\n");
        if (!ways[i].program) {
            clawt_secret_ref_free(fixture.ref);
            fixture.ref = clawt_secret_ref_new(CLAWT_SECRET_BACKEND_FILE,
                                               fixture.value);
        }
        ask(&fixture, &answer);
        wait_for(&answer, 1);
        g_assert_cmpstr(answer.value, ==, "s3cret");

        if (ways[i].leaves != NULL)
            put(fixture.value, ways[i].leaves);
        else
            g_assert_cmpint(g_unlink(fixture.value), ==, 0);
        if (ways[i].reload)
            clawt_secret_cache_expire(fixture.cache);
        clawt_secret_cache_test_age(fixture.cache, 60 * G_USEC_PER_SEC);

        ask(&fixture, &answer);
        wait_for(&answer, 2);
        if (ways[i].hours > 0) {
            g_assert_cmpstr(answer.value, ==, "s3cret");
            clawt_secret_cache_test_age(fixture.cache,
                                        ways[i].hours * G_TIME_SPAN_HOUR);
            ask(&fixture, &answer);
            wait_for(&answer, 3);
        }
        g_assert_cmpstr(answer.value, ==, ways[i].value);
        if (ways[i].value == NULL)
            g_assert_nonnull(answer.error);
        g_assert_false(clawt_secret_cache_is_current(fixture.cache,
                                                     fixture.ref));

        answer_clear(&answer);
        teardown(&fixture);
    }
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/secret-cache/one-run-beside-the-loop",
                    test_one_run_beside_the_loop);
    g_test_add_func("/secret-cache/failure-keeps-what-worked",
                    test_a_failure_keeps_what_worked);
    g_test_add_func("/secret-cache/refresh-under-way-runs-again",
                    test_a_refresh_under_way_runs_again);
    g_test_add_func("/secret-cache/file-is-read-at-once",
                    test_a_file_is_read_at_once);

    g_test_add_func("/secret-cache/taken-away", test_taken_away);

    return g_test_run();
}
