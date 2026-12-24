/*
 * test-revisions.c - The version store and its diff
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * - a save that changed nothing is not a version; one that did is the
 *   newest, read back whole, listed without its text, filtered by kind
 *   and subject; too large is refused; prune keeps the newest per subject;
 * - skill test runs: started, found by task, finished, the last per test;
 * - the diff: identical texts, a change in the middle with context, an
 *   insertion at the top, a deletion at the end, two changes far apart as
 *   two hunks, and the size guard;
 * - a skill test's verdict: expect and reject, case-insensitively;
 * - a config version keeps its secret references and its shape, so it
 *   parses and can be restored, and never a literal value (VENTURE #736).
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#include <string.h>

static ClawtRevisions *
open_store(gchar **out_dir)
{
    g_autoptr(GError) error = NULL;
    gchar *dir = g_dir_make_tmp("clawt-revisions-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "revisions.db", NULL);
    ClawtRevisions *store = clawt_revisions_new(path, &error);

    g_assert_no_error(error);
    *out_dir = dir;
    return store;
}

static void
test_record_and_read(void)
{
    g_autofree gchar *dir = NULL;
    g_autoptr(ClawtRevisions) store = open_store(&dir);
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) all = NULL;
    g_autoptr(JsonNode) one = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *kind = NULL;
    g_autofree gchar *subject = NULL;
    gint64 first;
    gint64 same;
    gint64 second;
    JsonObject *newest;

    first = clawt_revisions_record(store, "persona", "scout/SOUL.org",
                                   "one\n", "user", NULL, &error);
    g_assert_cmpint(first, >, 0);

    /* nothing changed: the same id, no new row */
    same = clawt_revisions_record(store, "persona", "scout/SOUL.org",
                                  "one\n", "user", NULL, &error);
    g_assert_cmpint(same, ==, first);

    second = clawt_revisions_record(store, "persona", "scout/SOUL.org",
                                    "two\n", "scout", "edited", &error);
    g_assert_cmpint(second, >, first);
    clawt_revisions_record(store, "config", "config", "agents: []\n", NULL,
                           NULL, &error);
    g_assert_no_error(error);

    text = clawt_revisions_get(store, first, &kind, &subject);
    g_assert_cmpstr(text, ==, "one\n");
    g_assert_cmpstr(kind, ==, "persona");
    g_assert_cmpstr(subject, ==, "scout/SOUL.org");
    g_assert_null(clawt_revisions_get(store, 9999, NULL, NULL));

    all = clawt_revisions_list(store, NULL, NULL, 0);
    g_assert_cmpuint(json_array_get_length(json_node_get_array(all)), ==, 3);

    one = clawt_revisions_list(store, "persona", "scout/SOUL.org", 0);
    g_assert_cmpuint(json_array_get_length(json_node_get_array(one)), ==, 2);
    newest = json_array_get_object_element(json_node_get_array(one), 0);
    g_assert_cmpint(json_object_get_int_member(newest, "id"), ==, second);
    g_assert_cmpstr(json_object_get_string_member(newest, "author"), ==,
                    "scout");
    g_assert_cmpstr(json_object_get_string_member(newest, "note"), ==,
                    "edited");
    g_assert_cmpint(json_object_get_int_member(newest, "bytes"), ==, 4);
    g_assert_false(json_object_has_member(newest, "text"));
    g_assert_cmpint(clawt_revisions_newest_id(store, "persona",
                                              "scout/SOUL.org"), ==, second);

    /* too large: refused, not cut */
    {
        gchar *huge = g_malloc(CLAWT_REVISIONS_MAX_BYTES + 2);

        memset(huge, 'x', CLAWT_REVISIONS_MAX_BYTES + 1);
        huge[CLAWT_REVISIONS_MAX_BYTES + 1] = '\0';
        g_assert_cmpint(clawt_revisions_record(store, "skill", "big", huge,
                                               NULL, NULL, &error), ==, 0);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
        g_free(huge);
    }

    /* prune: the newest per subject stays */
    g_assert_cmpuint(clawt_revisions_prune(store, 1), ==, 1);
    g_assert_null(clawt_revisions_get(store, first, NULL, NULL));
    {
        g_autofree gchar *kept = clawt_revisions_get(store, second, NULL,
                                                     NULL);

        g_assert_cmpstr(kept, ==, "two\n");
    }

    clawt_test_remove_tree(dir);
}

static void
test_skill_test_runs(void)
{
    g_autofree gchar *dir = NULL;
    g_autoptr(ClawtRevisions) store = open_store(&dir);
    g_autoptr(JsonNode) last = NULL;
    g_autofree gchar *skill = NULL;
    g_autofree gchar *test = NULL;
    JsonObject *object;

    g_assert_null(clawt_revisions_last_test_run(store, "release", "basic"));
    g_assert_cmpint(clawt_revisions_start_test_run(store, "release", "basic",
                                                   7, "scout", "task-1"),
                    >, 0);
    g_assert_true(clawt_revisions_test_run_for_task(store, "task-1", &skill,
                                                    &test));
    g_assert_cmpstr(skill, ==, "release");
    g_assert_cmpstr(test, ==, "basic");
    g_assert_false(clawt_revisions_test_run_for_task(store, "task-2", NULL,
                                                     NULL));

    clawt_revisions_finish_test_run(store, "task-1", "passed", "fine");
    g_assert_false(clawt_revisions_test_run_for_task(store, "task-1", NULL,
                                                     NULL));

    last = clawt_revisions_last_test_run(store, "release", "basic");
    object = json_node_get_object(last);
    g_assert_cmpstr(json_object_get_string_member(object, "state"), ==,
                    "passed");
    g_assert_cmpint(json_object_get_int_member(object, "revision"), ==, 7);
    g_assert_cmpstr(json_object_get_string_member(object, "task"), ==,
                    "task-1");

    clawt_test_remove_tree(dir);
}

static void
test_diff(void)
{
    g_autofree gchar *same = clawt_revisions_diff("a\nb\n", "a\nb\n", "x",
                                                  "y");
    g_autofree gchar *middle = clawt_revisions_diff(
        "1\n2\n3\n4\n5\n6\n7\n8\n9\n", "1\n2\n3\n4\nFIVE\n6\n7\n8\n9\n",
        "old", "new");
    g_autofree gchar *top = clawt_revisions_diff("b\nc\n", "a\nb\nc\n", "o",
                                                 "n");
    g_autofree gchar *end = clawt_revisions_diff("a\nb\nc\n", "a\nb\n", "o",
                                                 "n");
    g_autoptr(GString) left = g_string_new(NULL);
    g_autoptr(GString) right = NULL;
    g_autofree gchar *apart = NULL;
    guint i;

    g_assert_cmpstr(same, ==, "");

    g_assert_cmpstr(middle, ==,
        "--- old\n+++ new\n"
        "@@ -2,7 +2,7 @@\n"
        " 2\n 3\n 4\n-5\n+FIVE\n 6\n 7\n 8\n");

    g_assert_cmpstr(top, ==, "--- o\n+++ n\n@@ -1,2 +1,3 @@\n+a\n b\n c\n");
    g_assert_cmpstr(end, ==, "--- o\n+++ n\n@@ -1,3 +1,2 @@\n a\n b\n-c\n");

    /* two changes forty lines apart are two hunks */
    for (i = 0; i < 50; i++)
        g_string_append_printf(left, "line %u\n", i);
    right = g_string_new(left->str);
    g_string_replace(right, "line 5\n", "line five\n", 1);
    g_string_replace(right, "line 45\n", "line forty-five\n", 1);
    apart = clawt_revisions_diff(left->str, right->str, "a", "b");
    g_assert_nonnull(strstr(apart, "@@ -3,7 +3,7 @@"));
    g_assert_nonnull(strstr(apart, "@@ -43,7 +43,7 @@"));
    g_assert_nonnull(strstr(apart, "+line forty-five"));

    /* the size guard */
    {
        g_autoptr(GString) a = g_string_new(NULL);
        g_autoptr(GString) b = g_string_new(NULL);
        g_autofree gchar *guarded = NULL;

        for (i = 0; i < 4000; i++) {
            g_string_append_printf(a, "a%u\n", i);
            g_string_append_printf(b, "b%u\n", i);
        }
        guarded = clawt_revisions_diff(a->str, b->str, "a", "b");
        g_assert_nonnull(strstr(guarded, "too large to compare"));
    }
}

static void
test_skill_test_verdict(void)
{
    static const gchar *const expect[] = { "## Fixes", "release", NULL };
    static const gchar *const reject[] = { "TODO", NULL };
    g_autofree gchar *passed = clawt_daemon_skill_test_verdict(
        "## fixes\nThe Release went out.", expect, reject);
    g_autofree gchar *missing = clawt_daemon_skill_test_verdict(
        "## Fixes only", expect, reject);
    g_autofree gchar *rejected = clawt_daemon_skill_test_verdict(
        "## Fixes in this release. todo: more", expect, reject);

    g_assert_null(passed);
    g_assert_nonnull(strstr(missing, "\"release\""));
    g_assert_nonnull(strstr(rejected, "\"TODO\""));
}

/*
 * A config revision keeps references and shape and drops values
 * (VENTURE #736).  The line rule it used before took whatever followed
 * `access_token:` as the secret, so `{file: x}` became `{[REDACTED]` and
 * a block `file: x` became `[REDACTED] x`: the version did not parse and
 * could not be restored.
 */
#define GITHUB_TOKEN "ghp_abcdefghijklmnopqrstuvwxyz0123456789"
#define ANTHROPIC_KEY "sk-ant-api03-abcdefghijklmnopqrstuvwxyz"

static void
test_config_redaction(void)
{
    g_autofree gchar *dir = NULL;
    g_autoptr(ClawtRevisions) store = open_store(&dir);
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) loaded = NULL;
    g_autofree gchar *kept = NULL;
    const gchar *text =
        "# the fleet, by hand\n"
        "agents:\n"
        "  - id: scout   # keep this comment\n"
        "    env:\n"
        "      ANTHROPIC_API_KEY: " ANTHROPIC_KEY "\n"
        "    libreclaw:\n"
        "      tools:\n"
        "        password: hunter2hunter2\n"
        "        token_file: /run/secrets/tool\n"
        "integrations:\n"
        "  - name: home\n"
        "    type: matrix\n"
        "    homeserver: https://matrix.example.org\n"
        "    user_id: \"@scout:example.org\"\n"
        "    access_token: {file: hornbill-matrix-token}\n"
        "  - name: work\n"
        "    type: matrix\n"
        "    homeserver: https://matrix.example.org\n"
        "    user_id: \"@work:example.org\"\n"
        "    access_token:\n"
        "      file: work-matrix-token\n"
        "  - name: forge\n"
        "    type: matrix\n"
        "    homeserver: https://matrix.example.org\n"
        "    user_id: \"@forge:example.org\"\n"
        "    access_token: " GITHUB_TOKEN "\n"
        "  - name: plain\n"
        "    type: matrix\n"
        "    homeserver: https://matrix.example.org\n"
        "    user_id: \"@plain:example.org\"\n"
        "    access_token: plain-matrix-token\n";

    g_assert_cmpint(clawt_revisions_record(store, "config", "config", text,
                                           "user", NULL, &error), >, 0);
    g_assert_no_error(error);
    kept = clawt_revisions_get(store,
        clawt_revisions_newest_id(store, "config", "config"), NULL, NULL);
    g_assert_nonnull(kept);
    g_test_message("kept:\n%s", kept);

    /* it parses: a version that does not cannot be restored */
    loaded = clawt_config_load_from_string(kept, &error);
    g_assert_no_error(error);
    g_assert_nonnull(loaded);

    /* references, in either form, and the bare one, are kept */
    g_assert_nonnull(strstr(kept, "access_token: {file: hornbill-matrix-token}\n"));
    g_assert_nonnull(strstr(kept, "      file: work-matrix-token\n"));
    g_assert_nonnull(strstr(kept, "access_token: plain-matrix-token\n"));
    g_assert_nonnull(strstr(kept, "token_file: /run/secrets/tool\n"));

    /* no literal value, by shape or by name, in either place */
    g_assert_null(strstr(kept, GITHUB_TOKEN));
    g_assert_null(strstr(kept, ANTHROPIC_KEY));
    g_assert_null(strstr(kept, "hunter2"));
    g_assert_nonnull(strstr(kept, "ANTHROPIC_API_KEY: \"[REDACTED]\"\n"));
    g_assert_nonnull(strstr(kept, "password: \"[REDACTED]\"\n"));

    /* and the rest of the text as it was */
    g_assert_nonnull(strstr(kept, "# the fleet, by hand\n"));
    g_assert_nonnull(strstr(kept, "  - id: scout   # keep this comment\n"));
    g_assert_nonnull(strstr(kept, "homeserver: https://matrix.example.org\n"));

    clawt_test_remove_tree(dir);
}

/*
 * A secret in a block scalar is taken out up to its last line break: the
 * key after it stays on a line of its own and the version still loads.
 */
static void
test_a_block_secret_leaves_the_next_key(void)
{
    static const gchar *const forms[] = { "|", "|-", "|+", ">", NULL };
    guint i;

    for (i = 0; forms[i] != NULL; i++) {
        g_autofree gchar *dir = NULL;
        g_autoptr(ClawtRevisions) store = open_store(&dir);
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) loaded = NULL;
        g_autofree gchar *kept = NULL;
        g_autofree gchar *text = g_strdup_printf(
            "agents:\n"
            "  - id: scout\n"
            "    env:\n"
            "      SSH_PRIVATE_KEY: %s\n"
            "        hunter2hunter2\n"
            "        hunter3hunter3\n"
            "\n"
            "    model:\n"
            "      model: haiku\n", forms[i]);

        g_assert_cmpint(clawt_revisions_record(store, "config", "config",
                                               text, "user", NULL, &error),
                        >, 0);
        kept = clawt_revisions_get(store,
            clawt_revisions_newest_id(store, "config", "config"), NULL, NULL);
        g_test_message("kept:\n%s", kept);
        g_assert_null(strstr(kept, "hunter"));
        g_assert_nonnull(strstr(kept, "\n    model:\n"));

        loaded = clawt_config_load_from_string(kept, &error);
        g_assert_no_error(error);
        g_assert_cmpstr(clawt_agent_config_get_string(
            clawt_config_get_agent(loaded, "scout"), "model.model"), ==,
            "haiku");

        clawt_test_remove_tree(dir);
    }
}

/*
 * What a version left out comes from the configuration in force, matched
 * by key and by a list entry's id or name wherever it now is; with
 * nothing there to take, the restore is refused by name.
 */
static void
test_redacted_values_come_from_the_config(void)
{
    static const gchar *const kept =
        "# by hand\n"
        "agents:\n"
        "  - id: scout\n"
        "    env:\n"
        "      API_TOKEN: \"[REDACTED]\"   # the forge\n"
        "      MODE: old\n"
        "integrations:\n"
        "  - name: home\n"
        "    access_token: \"[REDACTED]\"\n";
    static const gchar *const now =
        "agents:\n"
        "  - id: other\n"
        "    env:\n"
        "      API_TOKEN: not-this-one\n"
        "  - id: scout\n"
        "    env:\n"
        "      API_TOKEN: live-value\n"
        "      MODE: new\n"
        "integrations:\n"
        "  - name: home\n"
        "    access_token: {file: home-token}\n";
    g_autoptr(GError) error = NULL;
    g_autofree gchar *filled = NULL;
    g_autofree gchar *plain = NULL;
    g_autofree gchar *none = NULL;

    filled = clawt_revisions_fill_redacted(kept, now, &error);
    g_assert_no_error(error);
    g_test_message("filled:\n%s", filled);
    g_assert_null(strstr(filled, "REDACTED"));
    g_assert_nonnull(strstr(filled, "live-value"));
    g_assert_null(strstr(filled, "not-this-one"));
    g_assert_nonnull(strstr(filled, "home-token"));
    g_assert_nonnull(strstr(filled, "MODE: old"));
    g_assert_nonnull(strstr(filled, "# by hand"));
    g_assert_nonnull(strstr(filled, "# the forge"));

    /* nothing left out: the bytes as they were */
    plain = clawt_revisions_fill_redacted("a:   1 # [x]\n", now, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(plain, ==, "a:   1 # [x]\n");

    none = clawt_revisions_fill_redacted(kept,
        "agents:\n  - id: scout\n    env: {API_TOKEN: live}\n", &error);
    g_assert_null(none);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message,
                            "integrations[home].access_token"));
    g_assert_null(strstr(error->message, "API_TOKEN"));
}

/* Credential names in any case and spelling, and a setting that is not. */
static void
test_credential_names(void)
{
    static const gchar *const secret[] = {
        "access_token", "ACCESS_TOKEN", "GITHUB_TOKEN", "api-key", "ApiKey",
        "OPENAI_API_KEY", "DB_PASS", "DB_PASSWORD", "SSH_PRIVATE_KEY",
        "GITLAB_PAT", "client-secret", "PGPASSWORD", "clientSecret", NULL
    };
    static const gchar *const plain[] = {
        "agents.computer.vm.ssh_key", "id", "keyboard", "MODE", "monkey",
        "path", NULL
    };
    guint i;

    for (i = 0; secret[i] != NULL; i++) {
        g_autofree gchar *path = g_strconcat("agents.env.", secret[i], NULL);

        g_test_message("%s", secret[i]);
        g_assert_true(clawt_change_key_is_credential(path, secret[i]));
    }
    for (i = 0; plain[i] != NULL; i++) {
        const gchar *dot = strrchr(plain[i], '.');

        g_test_message("%s", plain[i]);
        g_assert_false(clawt_change_key_is_credential(plain[i],
            dot != NULL ? dot + 1 : plain[i]));
    }
}

/*
 * More quick saves than versions are kept: the ones a prune would take
 * are never written, so a daemon that is stopping does not work through
 * them.  Shown by the row ids, which count every write.
 */
static void
test_a_backlog_keeps_only_what_is_kept(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-revisions-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "revisions.db", NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtRevisions) store = clawt_revisions_new(path, &error);
    g_autoptr(JsonNode) kept = NULL;
    g_autoptr(JsonNode) other = NULL;
    g_autofree gchar *newest = NULL;
    JsonArray *rows;
    gint64 id;
    guint i;

    g_assert_no_error(error);
    clawt_revisions_prune_later(store, 5);
    clawt_revisions_flush(store);

    /* the worker is held on the first while the rest arrive */
    clawt_revisions_set_delay_for_testing(store, 20);
    clawt_revisions_record_later(store, "skill", "other", "o", NULL, "me",
                                 NULL);
    for (i = 0; i < 100; i++) {
        g_autofree gchar *text = g_strdup_printf("version %u", i);

        /* twice: the same text again is not another version */
        clawt_revisions_record_later(store, "skill", "s", text, NULL, "me",
                                     NULL);
        clawt_revisions_record_later(store, "skill", "s", text, NULL, "me",
                                     NULL);
    }
    clawt_revisions_set_delay_for_testing(store, 0);
    clawt_revisions_flush(store);

    kept = clawt_revisions_list(store, "skill", "s", 100);
    rows = json_node_get_array(kept);
    g_assert_cmpuint(json_array_get_length(rows), >=, 5);
    id = json_object_get_int_member(json_array_get_object_element(rows, 0),
                                    "id");
    g_assert_cmpint(id, <, 50);
    newest = clawt_revisions_get(store, id, NULL, NULL);
    g_assert_cmpstr(newest, ==, "version 99");

    /* another subject's one version is its own */
    other = clawt_revisions_list(store, "skill", "other", 100);
    g_assert_cmpuint(json_array_get_length(json_node_get_array(other)), ==,
                     1);

    g_clear_object(&store);
    clawt_test_remove_tree(dir);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/revisions/record-and-read", test_record_and_read);
    g_test_add_func("/revisions/a-backlog-keeps-only-what-is-kept",
                    test_a_backlog_keeps_only_what_is_kept);
    g_test_add_func("/revisions/config-redaction", test_config_redaction);
    g_test_add_func("/revisions/block-secret-leaves-the-next-key",
                    test_a_block_secret_leaves_the_next_key);
    g_test_add_func("/revisions/redacted-values-come-from-the-config",
                    test_redacted_values_come_from_the_config);
    g_test_add_func("/revisions/credential-names", test_credential_names);
    g_test_add_func("/revisions/skill-test-runs", test_skill_test_runs);
    g_test_add_func("/revisions/diff", test_diff);
    g_test_add_func("/revisions/skill-test-verdict", test_skill_test_verdict);

    return g_test_run();
}
