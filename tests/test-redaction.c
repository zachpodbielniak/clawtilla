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
#include <time.h>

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

/*
 * The shapes providers issue now (#1034).  OpenAI's carry their kind after
 * the prefix, and the hyphen that put there stopped the older pattern.
 */
static void
test_current_provider_keys(void)
{
    static const gchar *const keys[] = {
        "sk-proj-Ab3dEf6hIj_kLm-nOp9rStUvWxYz0123",
        "sk-svcacct-Ab3dEf6hIjkLmnOp9rStUvWxYz0123",
        "sk-admin-Ab3dEf6hIjkLmnOp9rStUvWxYz0123",
        "sk-or-v1-0123456789abcdef0123456789abcdef",
        "sk-newkind-0123456789abcdef0123456789abcdef",
        "sk_live_0123456789abcdefABCDEF",
        "xai-0123456789abcdefABCDEF0123456789",
        "gsk_0123456789abcdefABCDEF0123456789",
        "hf_abcdefghijABCDEFGHIJabcdefghij",
        "npm_0123456789abcdefABCDEF0123456789abcd",
        /* Matrix, from Synapse and from its authentication service */
        "syt_" "em9l_AbCdEfGhIjKlMnOpQrSt_0aB1cD",
        "syr_" "em9l_AbCdEfGhIjKlMnOpQrSt_0aB1cD",
        "mct_" "AbCdEfGhIjKlMnOpQrStUvWxYz0123_0aB1cD",
        /* Twilio's API key */
        "SK" "0123456789abcdef0123456789abcdef",
        "crsr_0123456789abcdefABCDEF0123456789",
        "eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0.c2lnbmF0dXJl",
        /* The rest of the services a fleet is given keys to (#1034). */
        "AIza" "Ab3dEf6hIjkLmnOp9rStUvWxYz01234567a",
        "ya29." "a0Ab3dEf6hIjkLmnOp9rStUvWxYz0123456789",
        "GOCSPX-" "Ab3dEf6hIjkLmnOp9rStUvWxYz01",
        "SG." "Ab3dEf6hIjkLmnOp9rStUv" "."
            "Ab3dEf6hIjkLmnOp9rStUvWxYz0123456789Ab3dEf6",
        "123456789:" "AAb3dEf6hIjkLmnOp9rStUvWxYz01234567",
        "MTIzNDU2Nzg5MDEyMzQ1Njc4" ".Gb3dEf."
            "Ab3dEf6hIjkLmnOp9rStUvWxYz0123456789Ab",
        "dop_v1_" "0123456789abcdef0123456789abcdef"
            "0123456789abcdef0123456789abcdef",
        "shpat_" "0123456789abcdef0123456789abcdef",
        "lin_api_" "Ab3dEf6hIjkLmnOp9rStUvWxYz0123456789Ab3d",
        "ntn_" "Ab3dEf6hIjkLmnOp9rStUvWxYz0123456789Ab3dEf6hIj",
        "figd_" "Ab3dEf6hIjkLmnOp9rStUvWxYz0123456789Ab3d",
        "ATATT3xFfGF0" "Ab3dEf6hIjkLmnOp9rStUvWxYz0123456789",
        "hvs." "CAESIAb3dEf6hIjkLmnOp9rStUvWxYz0123456789",
        "dapi" "0123456789abcdef0123456789abcdef",
        "NRAK-" "AB3DEF6HIJKLMNOP9RSTUVWXYZ0",
        "glsa_" "Ab3dEf6hIjkLmnOp9rStUvWxYz012345" "_0a1b2c3d",
        "gldt-" "Ab3dEf6hIjkLmnOp9rSt",
        "nvapi-" "Ab3dEf6hIjkLmnOp9rStUvWxYz0123456789",
        "csk-" "ab3def6hijklmnop9rstuvwxyz0123456789ab3def6hijkl",
        "fw_" "Ab3dEf6hIjkLmnOp9rStUvWx",
        "tvly-" "dev-Ab3dEf6hIjkLmnOp9rStUvWxYz012345",
        "sk_" "0123456789abcdef0123456789abcdef0123456789abcdef",
        "AGE-SECRET-KEY-1" "QPZRY9X8GF2TVDW0S3JN54KHCE6MUA7LQPZRY9X8GF2TVDW0S"
            "3JN54KHCE",
        "eyJhbGciOiJkaXIiLCJlbmMiOiJBMjU2R0NNIn0" "..Ab3dEf6hIjkLmnOp"
            ".Ab3dEf6hIjkLmnOp9rStUvWxYz.Ab3dEf6hIjkLmnOp9rStUv",
        NULL
    };
    /* Where the address is the credential, or holds it. */
    static const gchar *const addresses[][2] = {
        { "https://hooks.slack.com/services/" "TAB3DEF6H/BAB3DEF6H/Ab3dEf6hIjkL",
          "https://hooks.slack.com/services/[REDACTED]" },
        { "https://discord.com/api/webhooks/123456789012345678/"
          "Ab3dEf6hIjkLmnOp9rStUvWxYz0123456789",
          "https://discord.com/api/webhooks/123456789012345678/[REDACTED]" },
        { "https://Ab3dEf6hIjkLmnOp9rStUvWxYz@git.example/x",
          "https://[REDACTED]@git.example/x" },
        { "https://b.example/f?X-Amz-Date=1&X-Amz-Signature="
          "0123456789abcdef0123456789abcdef",
          "https://b.example/f?X-Amz-Date=1&X-Amz-Signature=[REDACTED]" },
        { "postgres://u:hunter2x/y@h/db", "postgres://u:[REDACTED]@h/db" },
        { "PuTTY-User-Key-File-3: ssh-ed25519\nPrivate-Lines: 1\n"
          "AAAAIAb3dEf6hIjkLmnOp9rStUvWxYz0123456789\nPrivate-MAC: 1",
          "PuTTY-User-Key-File-3: ssh-ed25519\nPrivate-Lines: 1\n"
          "[REDACTED]\nPrivate-MAC: 1" },
        /* and what only looks like one */
        { "branch sk-fix-the-parser-for-long-names pushed",
          "branch sk-fix-the-parser-for-long-names pushed" },
        { "http://localhost:8080/a@b", "http://localhost:8080/a@b" }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(addresses); i++) {
        g_autofree gchar *out = clawt_redact_secrets(addresses[i][0]);

        g_assert_cmpstr(out, ==, addresses[i][1]);
    }

    for (i = 0; keys[i] != NULL; i++) {
        g_autofree gchar *said = g_strdup_printf("use %s for it", keys[i]);
        g_autofree gchar *out = clawt_redact_secrets(said);

        g_assert_cmpstr(out, ==, "use [REDACTED] for it");
    }
}

#define KEY_LINE_1 "b3BlbnNzaC1rZXktdjEAAAAABG5vbmUAAAAEbm9uZQAAAAAAAAABAAAAMw"
#define KEY_LINE_2 "AAAAtzc2gtZWQyNTUxOQAAACBub3RhcmVhbGtleW5vdGFyZWFsa2V5bm90"
#define KEY_LINE_3 "YXJlYQ=="
#define KEY_BEGIN  "-----BEGIN OPENSSH PRIVATE KEY-----"
#define KEY_END    "-----END OPENSSH PRIVATE KEY-----"

/*
 * A private key goes whole.  Only its BEGIN line went, which is the one
 * line of it that is no secret (#1034).
 */
static void
test_a_private_key_goes_whole(void)
{
    static const gchar *const cases[][2] = {
        /* as a file */
        { "key:\n" KEY_BEGIN "\n" KEY_LINE_1 "\n" KEY_LINE_2 "\n" KEY_LINE_3
          "\n" KEY_END "\nthen the rest",
          "key:\n[REDACTED]\nthen the rest" },
        /* on one line, as an env file or a JSON string has it */
        { "K=\"" KEY_BEGIN "\\n" KEY_LINE_1 "\\n" KEY_LINE_3 "\\n" KEY_END
          "\\n\" next", "K=\"[REDACTED]\\n\" next" },
        /* cut short */
        { KEY_BEGIN "\n" KEY_LINE_1 "\n" KEY_LINE_2 "\n" KEY_LINE_3,
          "[REDACTED]" },
        { KEY_BEGIN "\n" KEY_LINE_1 "\nand then some words",
          "[REDACTED]\nand then some words" },
        /* its beginning missing */
        { "x " KEY_LINE_2 "\n" KEY_LINE_3 "\n" KEY_END " y",
          "x [REDACTED] y" },
        { "-----BEGIN RSA PRIVATE KEY-----\nProc-Type: 4,ENCRYPTED\n"
          "DEK-Info: AES-128-CBC,0123456789ABCDEF\n\n" KEY_LINE_1 "\n"
          "-----END RSA PRIVATE KEY-----", "[REDACTED]" },
        /* two of them, and what stands between */
        { KEY_BEGIN "\n" KEY_LINE_1 "\n" KEY_END "\nand\n" KEY_BEGIN "\n"
          KEY_LINE_2 "\n" KEY_END, "[REDACTED]\nand\n[REDACTED]" },
        /* the marker in prose takes no words with it */
        { "a key starts with -----BEGIN PRIVATE KEY----- and a certificate "
          "does not",
          "a key starts with [REDACTED] and a certificate does not" },
        { "-----BEGIN CERTIFICATE-----\n" KEY_LINE_1
          "\n-----END CERTIFICATE-----",
          "-----BEGIN CERTIFICATE-----\n" KEY_LINE_1
          "\n-----END CERTIFICATE-----" }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree gchar *out = clawt_redact_secrets(cases[i][0]);

        g_assert_cmpstr(out, ==, cases[i][1]);
    }
}

/* The same key in an agent's log, where each line comes on its own. */
static void
test_a_private_key_line_by_line(void)
{
    static const gchar *const lines[][2] = {
        { "starting", "starting" },
        { KEY_BEGIN, "[REDACTED]" },
        { KEY_LINE_1, "[REDACTED]" },
        { "task-01m7eccee891gjaattmk is running",
          "task-01m7eccee891gjaattmk is running" },
        { "  " KEY_LINE_2, "  [REDACTED]" },
        { KEY_LINE_3, "[REDACTED]" },
        { KEY_END, KEY_END },
        { KEY_LINE_1, KEY_LINE_1 },
        { "done", "done" }
    };
    static const gchar *const mention[] = {
        "a file with " KEY_BEGIN " in it is a key",
        KEY_LINE_1,
        "3f786850e387550fdab836ed7e6dc881de23001b fix: a commit",
        NULL
    };
    ClawtRedactLines state = { 0, 0 };
    gsize i;

    /* The marker with words after it is a mention: what follows stays. */
    for (i = 0; mention[i] != NULL; i++) {
        g_autofree gchar *out = clawt_redact_log_line(&state, mention[i]);

        if (i > 0)
            g_assert_cmpstr(out, ==, mention[i]);
    }

    for (i = 0; i < G_N_ELEMENTS(lines); i++) {
        g_autofree gchar *out = clawt_redact_log_line(&state, lines[i][0]);

        g_assert_cmpstr(out, ==, lines[i][1]);
    }

    /* PuTTY's says how many lines it is, and a PGP one has headers. */
    {
        static const gchar *const others[][2] = {
            { "Private-Lines: 2", "Private-Lines: 2" },
            { KEY_LINE_1, "[REDACTED]" },
            { "c2hvcnQ=", "[REDACTED]" },
            { "Private-MAC: 00", "Private-MAC: 00" },
            { KEY_LINE_1, KEY_LINE_1 },
            { "-----BEGIN PGP PRIVATE KEY BLOCK-----", "[REDACTED]" },
            { "Version: GnuPG v2", "Version: GnuPG v2" },
            { "", "" },
            { KEY_LINE_1, "[REDACTED]" },
            { "-----END PGP PRIVATE KEY BLOCK-----",
              "-----END PGP PRIVATE KEY BLOCK-----" }
        };

        for (i = 0; i < G_N_ELEMENTS(others); i++) {
            g_autofree gchar *out =
                clawt_redact_log_line(&state, others[i][0]);

            g_assert_cmpstr(out, ==, others[i][1]);
        }
    }

    /* One that never ends does not hold the log for ever. */
    g_free(clawt_redact_log_line(&state, KEY_BEGIN));
    for (i = 0; i < 8; i++)
        g_free(clawt_redact_log_line(&state, "an ordinary line"));
    {
        g_autofree gchar *out = clawt_redact_log_line(&state, KEY_LINE_1);

        g_assert_cmpstr(out, ==, KEY_LINE_1);
    }
}

/*
 * What this thread has run for, in seconds.  Not the time that went by:
 * that is the machine's too, and a loaded one took 5.8 s by the clock
 * over what is allowed 5 (VENTURE #1133).
 */
static gdouble
thread_ran_for(void)
{
    struct timespec now;

    g_assert_cmpint(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now), ==, 0);

    return (gdouble)now.tv_sec + (gdouble)now.tv_nsec / 1e9;
}

/* What masking @length bytes of @unit, over and over, costs this thread. */
static gdouble
cost_of(const gchar *unit, gsize length)
{
    g_autoptr(GString) text = g_string_sized_new(length + 64);
    g_autofree gchar *out = NULL;
    gdouble started;

    while (text->len < length)
        g_string_append(text, unit);

    started = thread_ran_for();
    out = clawt_redact_secrets(text->str);
    g_assert_nonnull(out);

    return thread_ran_for() - started;
}

/*
 * Eight megabytes made to be slow.  A log line, a tool's output and a
 * task's result are as long as whoever wrote them likes, and the loop
 * waits for this; each of these took seconds, or minutes (#1034).  So
 * eight times the text costs about eight times as much: what goes over it
 * once per marker costs sixty-four times.  And none of it costs more than
 * a few times what ordinary text of that length does.
 *
 * clawt-test: serial /redaction/hostile-text-is-bounded
 */
static void
test_hostile_text_is_bounded(void)
{
    static const gchar *const units[] = {
        "-----BEGIN PRIVATE KEY-----\n",
        "-----BEGIN PRIVATE KEY-----\nProc-Type: 4,ENCRYPTED\n",
        "-----BEGIN ", "docker ", "docker -u a:", " -u a", "mysql -p",
        "http://a:", "sk-", "$A:", "${A}", "-u $A:", "Private-Lines: 1\n", "password: ", "eyJ."
    };
    const gsize eight_mb = 8 * 1024 * 1024;
    gdouble ordinary = cost_of("an ordinary line of a build's output\n",
                               eight_mb);
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(units); i++) {
        gdouble one = cost_of(units[i], 1024 * 1024);
        gdouble eight = cost_of(units[i], eight_mb);

        g_test_message("%s: %.3f s, %.2f s for eight times as much, where "
                       "ordinary text is %.2f s", units[i], one, eight,
                       ordinary);
        g_assert_cmpfloat(eight, <, 24 * MAX(one, 0.05));
        g_assert_cmpfloat(eight, <, 12 * ordinary);
    }
}

/*
 * A body as long as a key can be, with nothing that closes it, costs a
 * pass over the text and not one per marker.  (It cost the second for a
 * while: over a minute for this text, where one pass takes a second.)
 *
 * clawt-test: serial /redaction/many-open-keys
 */
static void
test_many_open_keys_are_quick(void)
{
    g_autoptr(GString) text = g_string_new(NULL);
    g_autofree gchar *out = NULL;
    gdouble started;
    guint i;

    for (i = 0; i < 120000; i++)
        g_string_append(text, KEY_BEGIN "\n" KEY_LINE_1 "\n");

    started = thread_ran_for();
    out = clawt_redact_secrets(text->str);
    g_assert_cmpfloat(thread_ran_for() - started, <, 20);
    g_assert_null(strstr(out, KEY_LINE_1));
}

/*
 * A variable's name is no secret, nor is a word a setting has instead of
 * one, nor a column; each was masked, and so held for a person.
 */
static void
test_no_secret_is_left(void)
{
    static const gchar *const same[] = {
        "curl -u \"$USER:$PASS\" https://h", "mysql -p$MYSQL_PWD shop",
        "sshpass -p \"$PW\" ssh h", "PASSWORD=$OTHER", "TOKEN=\"$A:$B\"",
        "tool --token auto", "AUTH=none", "token: null",
        "--sort-key=created_at", "foreign_key: users.id",
        "primary-key: id_number", NULL
    };
    guint i;

    for (i = 0; same[i] != NULL; i++) {
        g_autofree gchar *out = clawt_redact_secrets(same[i]);

        g_assert_cmpstr(out, ==, same[i]);
    }

    /* And these are values. */
    assert_redacted("password=$ecretword", "$ecretword");
    assert_redacted("password=nonesuch1", "nonesuch1");
    assert_redacted("password=$A:hunter2x", "hunter2x");
    assert_redacted("STRIPE_KEY=abcd1234", "abcd1234");
    assert_redacted("api_key: users.id", "users.id");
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

    assert_redacted("docker run -u 1000:1000 i && curl -u bob:hunter2pass h",
                    "hunter2pass");
    assert_redacted("docker run image curl -u bob:hunter2pass h",
                    "hunter2pass");
    assert_redacted("PASSWORD=hunter(2pass) ./run", "hunter(2pass");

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
        /* a container's user and group, and a call that returns one */
        "docker run -u 1000:1000 image",
        "podman run --rm --user app:staff image",
        "int auth = oauth_new(ctx);",
        "token = json_node_get_string(node), next",
        "git checkout sk-learn-some-hyphenated-branch-name-2024",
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
    g_test_add_func("/redaction/current-provider-keys",
                    test_current_provider_keys);
    g_test_add_func("/redaction/hostile-text-is-bounded",
                    test_hostile_text_is_bounded);
    g_test_add_func("/redaction/private-key-whole",
                    test_a_private_key_goes_whole);
    g_test_add_func("/redaction/private-key-line-by-line",
                    test_a_private_key_line_by_line);
    g_test_add_func("/redaction/many-open-keys",
                    test_many_open_keys_are_quick);
    g_test_add_func("/redaction/no-secret-is-left", test_no_secret_is_left);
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
