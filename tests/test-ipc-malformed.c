/*
 * test-ipc-malformed.c - Every frame kind, with nothing or nonsense in it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawt_ipc_payload_string() answers NULL for a member that is absent or
 * of another type, and a handler that hands that NULL to something which
 * needs a string takes the daemon, and every agent with it, down.  It has
 * been found one handler at a time (VENTURE #445, #446, #1020), so this
 * asks all of them.  The kinds are read out of the daemon's own source,
 * the way `make parity` reads them, so a new one is asked from the day it
 * is written.
 *
 * What it cannot see: a member that is only read after another request
 * has made something -- the fixture has one of each thing a client names,
 * and no more.
 */

#include "clawtilla.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#include "clawt-test-util.h"

/*
 * Seconds one kind's requests may take before a handler that never answers
 * fails the binary.  A limit for them all together was one on how busy the
 * machine is: some 350 kinds take a sanitizer's build minutes on a full one.
 */
#define WATCHDOG_SECONDS (240)

/* Microseconds a request is given before the next is sent behind it. */
#define PATIENCE (20 * 1000)

typedef struct {
    gchar *dir;
    GMainContext *context;
    ClawtDaemon *daemon;
    GSocket *socket;
    GString *heard;          /* what came back, up to the last answer */
    guint serial;
} Fixture;

/*
 * Kinds an empty payload is a complete, legitimate request for, whose
 * answer is outside this process.  Not asked: the suite opens no network
 * socket and starts no container.
 */
static const gchar *const not_asked[] = {
    "broker.restart", "broker.start", "broker.stop",
    /* asks whoever embeds the daemon to end it; the CLI's tests do */
    "control.shutdown",
    "connector.registry_refresh",
    "mailserver.restart", "mailserver.start", "mailserver.stop",
    "model.list", "usage.providers",
    NULL
};

/*
 * Asked after everything else: right, these take away or hold what the
 * other kinds are asked about.
 */
static const gchar *const asked_last[] = {
    ".remove", ".delete", ".forget", ".rename", ".reap", ".pause", ".archive",
    ".migrate_office", NULL
};

static gboolean
is_asked_last(const gchar *kind)
{
    guint i;

    for (i = 0; asked_last[i] != NULL; i++)
        if (g_str_has_suffix(kind, asked_last[i]))
            return TRUE;
    return FALSE;
}

/* What a member is sent as; every member of the payload at once. */
static const gchar *const wrong[] = {
    "null", "7", "false", "\"\"", "\"/no/such/thing\"", "{}",
    "[]", "[null]", "[{}]", "{\"id\":7}", NULL
};

/*
 * Members that name something the fixture has.  Sent right while the rest
 * are wrong, a request gets past the first check to the members after it.
 */
static const gchar *const right[] = {
    /* nothing named: the first check itself */
    "",
    "\"agent\":\"bot\",\"id\":\"bot\",\"agent_id\":\"bot\",\"room\":\"ops\"",
    "\"agent\":\"bot\",\"id\":\"ops\",\"room\":\"ops\",\"team\":\"red\"",
    "\"agent\":\"bot\",\"id\":\"morning\",\"kind\":\"agent\",\"name\":\"red\"",
    "\"agent\":\"bot\",\"id\":\"proj\",\"project\":\"proj\",\"alias\":\"peer\"",
    "\"agent\":\"bot\",\"id\":\"new-one\",\"name\":\"new-one\",\"type\":\"none\"",
    NULL
};

/* The distinct first captures of @pattern in the daemon's sources, sorted. */
static GPtrArray *
from_daemon_sources(const gchar *pattern)
{
    g_autofree gchar *dir = g_build_filename(CLAWT_TEST_SRCDIR, "src", "core",
                                             NULL);
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                       g_free, NULL);
    g_autoptr(GRegex) regex = g_regex_new(pattern, 0, 0, NULL);
    g_autoptr(GDir) listing = g_dir_open(dir, 0, NULL);
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer key;
    const gchar *name;

    g_assert_nonnull(regex);
    g_assert_nonnull(listing);

    while ((name = g_dir_read_name(listing)) != NULL) {
        g_autofree gchar *path = g_build_filename(dir, name, NULL);
        g_autofree gchar *text = NULL;
        g_autoptr(GMatchInfo) match = NULL;

        if (!g_str_has_suffix(name, ".c"))
            continue;

        g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
        g_regex_match(regex, text, 0, &match);
        while (g_match_info_matches(match)) {
            g_hash_table_add(seen, g_match_info_fetch(match, 1));
            g_match_info_next(match, NULL);
        }
    }

    g_hash_table_iter_init(&iter, seen);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_ptr_array_add(out, g_strdup(key));
    g_ptr_array_sort_values(out, (GCompareFunc)strcmp);

    return out;
}

/* The daemon's IPC socket, spoken to as any client would, a line at a time. */
static void
dial(Fixture *fixture)
{
    g_autofree gchar *path = g_build_filename(fixture->dir, "daemon.sock", NULL);
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    g_autoptr(GError) error = NULL;

    fixture->socket = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
                                   G_SOCKET_PROTOCOL_DEFAULT, &error);
    g_assert_no_error(error);
    g_assert_true(g_socket_connect(fixture->socket, address, NULL, &error));
    g_assert_no_error(error);
    g_socket_set_blocking(fixture->socket, FALSE);
    fixture->heard = g_string_new(NULL);
}

/* What is being asked, and every critical it logged, by kind. */
static const gchar *asking = NULL;
/* A worker's critical arrives from the worker. */
static GMutex criticals_lock;
static GPtrArray *criticals = NULL;

/*
 * A NULL that a g_return_val_if_fail() caught is the same mistake as one
 * that crashed: the handler never looked.  Kept rather than fatal, so one
 * run names every handler; a refusal is free to warn.
 */
static void
note_critical(const gchar *domain, GLogLevelFlags level, const gchar *message,
              gpointer user_data)
{
    g_autofree gchar *line = NULL;

    (void)user_data;
    if ((level & G_LOG_LEVEL_MASK) > G_LOG_LEVEL_CRITICAL)
        return;
    line = g_strdup_printf("%s: %s: %s", asking != NULL ? asking : "(idle)",
                           domain != NULL ? domain : "", message);
    g_mutex_lock(&criticals_lock);
    if (!g_ptr_array_find_with_equal_func(criticals, line, g_str_equal, NULL))
        g_ptr_array_add(criticals, g_steal_pointer(&line));
    g_mutex_unlock(&criticals_lock);
}

/*
 * Sends one request and turns the daemon until it is answered, or for
 * @patience microseconds: one that waits for something else is answered
 * later, and that answer is read past by whatever is asked next.  Over
 * the socket, not clawt_daemon_handle_request(), which refuses whatever
 * has to be answered later before the payload is looked at.
 *
 * Returns: %TRUE if it was answered
 */
static gboolean
ask(Fixture *fixture, const gchar *kind, const gchar *payload, gint64 patience)
{
    g_autofree gchar *line = NULL;
    g_autofree gchar *answer = NULL;
    gint64 until = 0;
    gsize sent = 0;
    gsize length;

    asking = kind;
    /* The last of these is what a crash was about. */
    g_test_message("%s %.300s", kind, payload != NULL ? payload : "(none)");
    fixture->serial++;
    line = g_strdup_printf("{\"v\":1,\"id\":\"t%u\",\"kind\":\"%s\"%s%s}\n",
                           fixture->serial, kind,
                           payload != NULL ? ",\"payload\":" : "",
                           payload != NULL ? payload : "");
    length = strlen(line);
    answer = g_strdup_printf("\"id\":\"t%u\"", fixture->serial);

    while (sent < length || strstr(fixture->heard->str, answer) == NULL) {
        gchar buffer[65536];
        gssize n;

        /* Counted from when it is all sent, which a busy machine delays. */
        if (until != 0 && g_get_monotonic_time() > until)
            break;
        if (sent < length) {
            n = g_socket_send(fixture->socket, line + sent, length - sent, NULL,
                              NULL);
            sent += n > 0 ? (gsize)n : 0;
            if (sent == length)
                until = g_get_monotonic_time() + patience;
        }
        g_main_context_iteration(fixture->context, FALSE);
        n = g_socket_receive(fixture->socket, buffer, sizeof(buffer), NULL, NULL);
        /* 0 is the daemon hanging up on a client it should have refused. */
        g_assert_cmpint(n, !=, 0);
        if (n > 0)
            g_string_append_len(fixture->heard, buffer, n);
    }
    if (strstr(fixture->heard->str, answer) == NULL)
        return FALSE;
    g_string_truncate(fixture->heard, 0);
    return TRUE;
}

static void
setup(Fixture *fixture)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-malformed-XXXXXX", NULL);
    path = g_build_filename(fixture->dir, "config.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "  libreclaw_binary: /bin/false\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "skills:\n  dir: \"%s/skills\"\n  extra_dirs: []\n"
        "federation:\n  enabled: true\n"
        "teams:\n  - id: red\n    name: Red\n"
        "agents:\n  - id: bot\n    name: Bot\n    team: red\n"
        "rooms:\n  - id: ops\n    name: Ops\n    members: [bot]\n"
        "routines:\n"
        "  - id: morning\n    agent: bot\n    schedule: daily\n"
        "    prompt: hi\n    enabled: false\n"
        "projects:\n  - id: proj\n    name: Proj\n"
        "defaults:\n  autostart: false\n  workspace_root: \"%s/agents\"\n",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir, fixture->dir,
        fixture->dir);
    g_assert_true(g_file_set_contents(path, yaml, -1, NULL));

    fixture->context = g_main_context_new();
    fixture->daemon = clawt_daemon_new(path, fixture->context);
    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);
    dial(fixture);
}

static void
teardown(Fixture *fixture)
{
    g_clear_object(&fixture->socket);
    g_string_free(fixture->heard, TRUE);
    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);
    while (g_main_context_iteration(fixture->context, FALSE))
        ;
    g_clear_pointer(&fixture->context, g_main_context_unref);
    clawt_test_remove_tree(fixture->dir);
    g_clear_pointer(&fixture->dir, g_free);
}

/* {@named, and every key in @keys that it does not name as @value} */
static gchar *
payload_of(GPtrArray *keys, const gchar *named, const gchar *value)
{
    GString *out = g_string_new("{");
    guint i;

    g_string_append(out, named);
    for (i = 0; i < keys->len; i++) {
        const gchar *key = g_ptr_array_index(keys, i);
        g_autofree gchar *quoted = g_strdup_printf("\"%s\":", key);

        if (strstr(named, quoted) != NULL)
            continue;
        g_string_append_printf(out, "%s%s%s", out->len > 1 ? "," : "", quoted,
                               value);
    }
    g_string_append_c(out, '}');
    return g_string_free(out, FALSE);
}

static void
test_every_kind(void)
{
    g_autoptr(GPtrArray) kinds = from_daemon_sources(
        "kind, \"([a-z_]+\\.[a-z_.]+)\"");
    g_autoptr(GPtrArray) keys = from_daemon_sources(
        "payload[a-z_]*, \"([a-z_]+)\"");
    g_autoptr(GPtrArray) payloads = g_ptr_array_new_with_free_func(g_free);
    static const gchar *const whole[] = {
        "{}", "null", "[]", "\"id\"", "7", NULL
    };
    GLogLevelFlags fatal;
    GLogFunc handler;
    Fixture fixture = { 0 };
    guint i;
    guint j;

    /* Far fewer than there are is a pattern that stopped matching. */
    g_assert_cmpuint(kinds->len, >, 300);
    g_assert_cmpuint(keys->len, >, 150);

    g_ptr_array_add(payloads, NULL);
    for (i = 0; whole[i] != NULL; i++)
        g_ptr_array_add(payloads, g_strdup(whole[i]));
    for (i = 0; right[i] != NULL; i++)
        for (j = 0; wrong[j] != NULL; j++)
            g_ptr_array_add(payloads, payload_of(keys, right[i], wrong[j]));

    criticals = g_ptr_array_new_with_free_func(g_free);
    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    handler = g_log_set_default_handler(note_critical, NULL);
    setup(&fixture);

    for (i = 0; i < 2 * kinds->len; i++) {
        const gchar *kind = g_ptr_array_index(kinds, i % kinds->len);

        if (is_asked_last(kind) != (i >= kinds->len)
            || g_strv_contains(not_asked, kind))
            continue;
        alarm(WATCHDOG_SECONDS);
        for (j = 0; j < payloads->len; j++)
            ask(&fixture, kind, g_ptr_array_index(payloads, j), PATIENCE);
    }

    g_assert_true(ask(&fixture, "control.status", NULL, 30 * G_USEC_PER_SEC));
    asking = NULL;
    teardown(&fixture);
    g_log_set_default_handler(handler, NULL);
    g_log_set_always_fatal(fatal);

    for (i = 0; i < criticals->len; i++)
        g_test_message("critical: %s", (gchar *)g_ptr_array_index(criticals, i));
    g_assert_cmpuint(criticals->len, ==, 0);
    g_clear_pointer(&criticals, g_ptr_array_unref);
}

int
main(int argc, char **argv)
{
    clawt_test_init(&argc, &argv);
    alarm(WATCHDOG_SECONDS);
    g_test_add_func("/ipc-malformed/every-kind", test_every_kind);
    return g_test_run();
}
