/*
 * test-redaction.c - What clawt_redact_secrets() actually catches
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Redaction is applied on the way *in* -- to the event log, to
 * transcripts, to the transcript index and to an agent's log ring --
 * because everything it guards is replayed into a model's context or
 * pasted into a bug report, and a key that reached one of those is there
 * for ever.  That makes its coverage a security property rather than a
 * nicety, and coverage is the half a caller cannot see: a pattern that
 * does not match reports nothing, so a credential it misses looks
 * exactly like a line that held no credential.
 *
 * Asserted on shapes this daemon actually brokers, not on a
 * representative sample.
 */

#include <clawtilla.h>

#include <string.h>

/* The secret is gone and something says so in its place. */
static void
assert_redacted(const gchar *line, const gchar *secret)
{
    g_autofree gchar *out = clawt_redact_secrets(line);

    g_assert_nonnull(out);

    if (strstr(out, secret) != NULL)
        g_error("'%s' survived redaction: %s", secret, out);

    g_assert_nonnull(strstr(out, "[REDACTED]"));
}

/*
 * An HTTP header is how every connector, the venture bridge and ntfy
 * carry a credential, and it was the one shape the assignment patterns
 * structurally could not see: after "auth" comes "orization", not a
 * separator, and after "bearer" comes a space rather than a ":" or "=".
 * So `Authorization: Bearer <opaque token>` -- which is what a libreclaw
 * child writes when it logs a request -- went through untouched.
 */
static void
test_an_authorization_header(void)
{
    assert_redacted("GET /v1/x\nAuthorization: Bearer "
                    "eyJhbGciOiJIUzI1NiJ9.payload.signature",
                    "eyJhbGciOiJIUzI1NiJ9.payload.signature");

    assert_redacted("authorization: bearer 0123456789abcdef0123456789abcdef",
                    "0123456789abcdef0123456789abcdef");

    assert_redacted("Proxy-Authorization: Basic "
                    "dXNlcjpodW50ZXIyaHVudGVyMg==",
                    "dXNlcjpodW50ZXIyaHVudGVyMg==");

    /* And the scheme word on its own, with no header name in front. */
    assert_redacted("curl -H 'Bearer sometokenvaluehere1234'",
                    "sometokenvaluehere1234");
}

/*
 * The scheme after a name that is not `Authorization`.  The assignment
 * pattern took one word for the value, and the word was "Bearer".
 */
static void
test_a_scheme_before_the_value(void)
{
    g_autofree gchar *header =
        clawt_redact_secrets("X-Auth-Token: Bearer opaquevalue1234567890");

    assert_redacted("X-Auth-Token: Bearer opaquevalue1234567890",
                    "opaquevalue1234567890");
    assert_redacted("{\"auth\": \"Bearer opaquevalue1234567890\"}",
                    "opaquevalue1234567890");
    assert_redacted("HTTP_AUTH=\"Basic dXNlcjpodW50ZXIyaHVudGVyMg==\"",
                    "dXNlcjpodW50ZXIyaHVudGVyMg");
    assert_redacted("token: Bearer opaquevalue1234567890",
                    "opaquevalue1234567890");
    assert_redacted("api_key: ApiKey opaquevalue1234567890",
                    "opaquevalue1234567890");

    assert_redacted("token: Bearer \"opaquevalue1234567890\"",
                    "opaquevalue1234567890");

    /* The next line is not the value: this one is a word of its own. */
    assert_redacted("password: digest\nuser: somebody", "digest");

    /* The scheme stays, as it does after Authorization. */
    g_assert_cmpstr(header, ==, "X-Auth-Token: Bearer [REDACTED]");

    /* And a value that is one word is still the value. */
    assert_redacted("token: opaquevalue1234567890", "opaquevalue1234567890");
}

/*
 * The header name and the scheme survive.
 *
 * A log line reading "[REDACTED]" says nothing about which request it
 * was; the value is the part that must not be kept, and the shape around
 * it is the part worth keeping.
 */
static void
test_the_header_stays_readable(void)
{
    g_autofree gchar *out =
        clawt_redact_secrets("Authorization: Bearer ghp_"
                             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");

    g_assert_nonnull(strstr(out, "Authorization"));
    g_assert_nonnull(strstr(out, "[REDACTED]"));
}

/*
 * The forge tokens this project's own tooling handles.  gitctl drives
 * GitHub, GitLab, Forgejo and Gitea, and only GitHub's shapes were on
 * the list.
 */
static void
test_forge_tokens(void)
{
    assert_redacted("pushed with glpat-AAAAAAAAAAAAAAAAAAAA",
                    "glpat-AAAAAAAAAAAAAAAAAAAA");
    assert_redacted("runner glrt-BBBBBBBBBBBBBBBBBBBB",
                    "glrt-BBBBBBBBBBBBBBBBBBBB");
    assert_redacted("ghp_cccccccccccccccccccccccccccccccccccc",
                    "ghp_cccccccccccccccccccccccccccccccccccc");
    assert_redacted("github_pat_11ABCDEFG0abcdefghijklmnop",
                    "github_pat_11ABCDEFG0abcdefghijklmnop");
}

/* The rest of the Slack family, and the two cloud shapes. */
static void
test_other_well_known_shapes(void)
{
    assert_redacted("xoxp-1111111111-2222222222-abcdefgh",
                    "xoxp-1111111111-2222222222-abcdefgh");
    assert_redacted("xapp-1-A00000000-1111111111-abcdef",
                    "xapp-1-A00000000-1111111111-abcdef");
    assert_redacted("AIzaSyA00000000000000000000000000000000",
                    "AIzaSyA00000000000000000000000000000000");
    assert_redacted("AKIAIOSFODNN7EXAMPLE", "AKIAIOSFODNN7EXAMPLE");
}

/* The shapes that were already covered, so widening did not narrow. */
static void
test_the_original_shapes_still_match(void)
{
    assert_redacted("ANTHROPIC_API_KEY=sk-ant-api03-"
                    "abcdefghijklmnopqrstuvwxyz",
                    "sk-ant-api03-abcdefghijklmnopqrstuvwxyz");
    assert_redacted("password: hunter2hunter2", "hunter2hunter2");
    assert_redacted("access_token = syt_YWdlbnQ_abcdefghij_012345",
                    "syt_YWdlbnQ_abcdefghij_012345");
    assert_redacted("-----BEGIN OPENSSH PRIVATE KEY-----",
                    "-----BEGIN OPENSSH PRIVATE KEY-----");
}

/*
 * Ordinary prose is left alone.
 *
 * A redaction that fires on anything long turns a transcript into
 * "[REDACTED]" and teaches everybody to stop reading it, which is how a
 * real one gets skimmed past.
 */
static void
test_ordinary_text_is_untouched(void)
{
    g_autofree gchar *out = clawt_redact_secrets(
        "The deploy finished at 14:02 and the container is healthy. "
        "See https://example.org/runs/1234 for the log.");

    g_assert_null(strstr(out, "REDACTED"));
}

/*
 * A task id is `task-` and twenty letters and digits, which an unanchored
 * `sk-` pattern read as a key: every event detail, transcript line and
 * settle notice naming a task said "ta[REDACTED]".  The key beside it in
 * the same line is still caught.
 */
static void
test_a_generated_task_id_is_not_a_key(void)
{
    g_autofree gchar *id = clawt_generate_id("task");
    g_autofree gchar *line = g_strdup_printf(
        "Task %s is finished; it used sk-abcdefghijklmnopqrstuvwx", id);
    g_autofree gchar *out = clawt_redact_secrets(line);

    g_assert_nonnull(strstr(out, id));
    g_assert_null(strstr(out, "sk-abcdefghijklmnopqrstuvwx"));
    g_assert_nonnull(strstr(out, "[REDACTED]"));
}

/*
 * Best effort, and the docs say so.
 *
 * An opaque OAuth access token pasted on its own has no shape to
 * recognise -- no prefix, no key word, no header -- so it is not caught,
 * and pinning that here is the difference between a documented limit and
 * a surprise.  The remedy for those is that a secret never reaches these
 * sinks in the first place, which is what the rest of the tree enforces.
 */
static void
test_a_bare_opaque_token_is_a_known_gap(void)
{
    g_autofree gchar *out =
        clawt_redact_secrets("gAAAAABmZm9vYmFyYmF6cXV1eA");

    g_assert_null(strstr(out, "REDACTED"));
}

/*
 * A token's shape inside an ordinary word is not a token.
 *
 * Task ids are "task-" and twenty letters and digits, which ends in
 * exactly the shape of an OpenAI key ("sk-" and twenty) -- so every
 * daemon notice naming a task reached its agent as "ta[REDACTED]".
 */
static void
test_a_task_id_is_not_a_key(void)
{
    g_autofree gchar *out = clawt_redact_secrets(
        "[clawtilla] Task task-01m7eccee891gjaattmk failed. Retry it "
        "with task_id task-01m7eccee891gjaattmk.");
    g_autofree gchar *risk = clawt_redact_secrets(
        "a risk-0123456789abcdefghij0123 row and a sinkghp_"
        "0123456789abcdefghij0123 label");

    g_assert_null(strstr(out, "REDACTED"));
    g_assert_nonnull(strstr(out, "task-01m7eccee891gjaattmk failed"));
    g_assert_null(strstr(risk, "REDACTED"));

    /* and the real thing on its own, or after punctuation, still goes */
    assert_redacted("key sk-0123456789abcdefghijABCD here",
                    "sk-0123456789abcdefghijABCD");
    assert_redacted("(ghp_0123456789abcdefghijABCD)",
                    "ghp_0123456789abcdefghijABCD");
}

/*
 * VENTURE #178: shapes a command line carries a password in that are not
 * "key = value": curl's -u/--user (the user stays, the password goes),
 * a password glued to a MySQL client's -p, and environment names that
 * say password or key without being one of the assignment keys.
 */
static void
test_command_line_passwords(void)
{
    assert_redacted("curl -u bob:hunter2pass https://example.org",
                    "hunter2pass");
    assert_redacted("curl --user bob:hunter2pass https://example.org",
                    "hunter2pass");
    assert_redacted("curl --user=bob:hunter2pass https://example.org",
                    "hunter2pass");
    assert_redacted("mysql -uroot -phunter2pass shop", "hunter2pass");
    assert_redacted("mysqldump -h db -phunter2pass shop", "hunter2pass");
    assert_redacted("DB_PW=hunter2pass ./run", "hunter2pass");
    assert_redacted("export STRIPE_KEY=hunter2pass", "hunter2pass");
    assert_redacted("SMTP_PASS=hunter2pass sendmail", "hunter2pass");

    /* What is around the password is still there to read. */
    {
        g_autofree gchar *out = clawt_redact_secrets(
            "curl -u bob:hunter2pass https://example.org/x");

        g_assert_nonnull(strstr(out, "-u bob:"));
        g_assert_nonnull(strstr(out, "https://example.org/x"));
    }
}

/* ...and the -p and -u that are not passwords are left alone. */
static void
test_command_line_flags_untouched(void)
{
    static const gchar *const lines[] = {
        "mkdir -p /tmp/x",
        "ssh -p 2222 host",
        "git add -p",
        "cp -pr a b",
        "sort -u names.txt",
        "curl -u bob https://example.org",
        "PATH=/usr/bin:/bin make",
        NULL
    };
    guint i;

    for (i = 0; lines[i] != NULL; i++) {
        g_autofree gchar *out = clawt_redact_secrets(lines[i]);

        g_assert_cmpstr(out, ==, lines[i]);
    }
}

/*
 * One byte that is not UTF-8 used to turn redaction off for the whole
 * text (VENTURE #742): GRegex refuses such a subject, g_regex_replace()
 * returned NULL, and the original was kept -- key and all -- for the log
 * ring and every client.
 */
static void
test_invalid_utf8_is_still_redacted(void)
{
    const gchar *secret = "sk-ant-api03-AbCdEfGhIjKlMnOpQrStUv";
    g_autofree gchar *line = g_strdup_printf(
        "POST /v1/messages \xff\xfe Authorization: Bearer %s x-api-key=%s",
        secret, secret);
    g_autofree gchar *out = clawt_redact_secrets(line);

    assert_redacted(line, secret);

    /* What comes back is valid, so whatever reads it next can too. */
    g_assert_true(g_utf8_validate(out, -1, NULL));
    g_assert_nonnull(strstr(out, "POST /v1/messages"));
}

static void
test_null_survives(void)
{
    g_assert_null(clawt_redact_secrets(NULL));
}

/*
 * The shapes are compiled by the first call and by no other.  Every field
 * of every event goes through here on the daemon's loop, and compiling
 * all of them each time made a one-letter value cost 95 us.  Registered
 * first, so its first call is the process's.
 */
static void
test_a_redaction_compiles_nothing(void)
{
    const guint rounds = 300;
    gint64 started = g_get_monotonic_time();
    gint64 first;
    gint64 later;
    guint i;

    g_free(clawt_redact_secrets("running"));
    first = g_get_monotonic_time() - started;

    started = g_get_monotonic_time();
    for (i = 0; i < rounds; i++)
        g_free(clawt_redact_secrets("running"));
    later = g_get_monotonic_time() - started;

    g_test_message("first %" G_GINT64_FORMAT " us, then %.2f us each", first,
                   (gdouble)later / rounds);
    g_assert_cmpint(later / rounds, <, first / 4);
}

/*
 * A copy carries what the event holds, which was redacted on the way in.
 * The bus copies every event it keeps, so looking again doubled the cost.
 */
static void
test_copying_an_event_looks_at_nothing_again(void)
{
    g_autoptr(ClawtEvent) event = clawt_event_new("message", "room");
    g_autofree gchar *body = g_strnfill(200000, 'a');
    gint64 started;
    gint64 setting;
    gint64 copying;
    guint i;

    started = g_get_monotonic_time();
    for (i = 0; i < 5; i++)
        clawt_event_set_detail(event, "body", body);
    setting = g_get_monotonic_time() - started;

    clawt_event_set_detail(event, "note", "token=abcdefgh1234");
    clawt_event_set_detail_int(event, "count", -1234567890123LL);

    started = g_get_monotonic_time();
    for (i = 0; i < 5; i++) {
        g_autoptr(ClawtEvent) copy = clawt_event_copy(event);

        g_assert_cmpstr(clawt_event_get_detail(copy, "body"), ==, body);
        g_assert_cmpstr(clawt_event_get_detail(copy, "note"), ==,
                        "token=[REDACTED]");
        g_assert_cmpstr(clawt_event_get_detail(copy, "count"), ==,
                        "-1234567890123");
    }
    copying = g_get_monotonic_time() - started;

    g_test_message("set %" G_GINT64_FORMAT " us, copy %" G_GINT64_FORMAT
                   " us", setting, copying);
    g_assert_cmpint(copying, <, setting / 2);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/redaction/compiles-nothing",
                    test_a_redaction_compiles_nothing);
    g_test_add_func("/redaction/authorization-header",
                    test_an_authorization_header);
    g_test_add_func("/redaction/scheme-before-the-value",
                    test_a_scheme_before_the_value);
    g_test_add_func("/redaction/header-stays-readable",
                    test_the_header_stays_readable);
    g_test_add_func("/redaction/forge-tokens", test_forge_tokens);
    g_test_add_func("/redaction/well-known-shapes",
                    test_other_well_known_shapes);
    g_test_add_func("/redaction/original-shapes",
                    test_the_original_shapes_still_match);
    g_test_add_func("/redaction/prose-untouched",
                    test_ordinary_text_is_untouched);
    g_test_add_func("/redaction/opaque-token-gap",
                    test_a_bare_opaque_token_is_a_known_gap);
    g_test_add_func("/redaction/task-id-is-not-a-key",
                    test_a_task_id_is_not_a_key);
    g_test_add_func("/redaction/generated-task-id-is-not-a-key",
                    test_a_generated_task_id_is_not_a_key);
    g_test_add_func("/redaction/command-line-passwords",
                    test_command_line_passwords);
    g_test_add_func("/redaction/command-line-flags-untouched",
                    test_command_line_flags_untouched);
    g_test_add_func("/redaction/invalid-utf8",
                    test_invalid_utf8_is_still_redacted);
    g_test_add_func("/redaction/null", test_null_survives);
    g_test_add_func("/redaction/event-copy-is-plain",
                    test_copying_an_event_looks_at_nothing_again);

    return g_test_run();
}
