/*
 * test-ephemeral.c - Team tags, and the helpers agents spawn and reap
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The library half: tag syntax, the well-known table, which team a tag
 * means, the fleet warnings, and the name generator.  The daemon half
 * drives spawning and reaping against a fixture fleet with two parents,
 * because "only the parent may reap" is a rule about two agents and a
 * test with one cannot see it broken.  Spawned helpers are made but not
 * started (ephemeral_no_start): make test runs no agent CLI.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"

#include <glib/gstdio.h>
#include <string.h>

/* ── Tags ───────────────────────────────────────────────────────── */

static void
test_tag_syntax(void)
{
    g_assert_true(clawt_team_tag_is_valid("ephemeral"));
    g_assert_true(clawt_team_tag_is_valid("night-shift2"));
    g_assert_true(clawt_team_tag_is_valid("acme:night-shift"));

    g_assert_false(clawt_team_tag_is_valid(NULL));
    g_assert_false(clawt_team_tag_is_valid(""));
    g_assert_false(clawt_team_tag_is_valid("Ephemeral"));
    g_assert_false(clawt_team_tag_is_valid("2fast"));
    g_assert_false(clawt_team_tag_is_valid("trailing-"));
    g_assert_false(clawt_team_tag_is_valid("a:b:c"));
    g_assert_false(clawt_team_tag_is_valid(":ephemeral"));
    g_assert_false(clawt_team_tag_is_valid("has space"));
}

/* Every well-known tag is valid, documented, and found by name. */
static void
test_well_known_table(void)
{
    g_autofree gchar *doc_path = g_build_filename(CLAWT_TEST_FIXTURES, "..", "..",
                                                  "docs", "team-tags.org", NULL);
    g_autofree gchar *doc = NULL;
    guint i;

    g_assert_cmpuint(clawt_team_tag_count(), >, 0);
    g_assert_null(clawt_team_tag_nth(clawt_team_tag_count()));
    g_assert_true(g_file_get_contents(doc_path, &doc, NULL, NULL));

    for (i = 0; i < clawt_team_tag_count(); i++) {
        const ClawtTeamTagInfo *info = clawt_team_tag_nth(i);
        g_autofree gchar *row = g_strdup_printf("| =%s= |", info->name);

        g_assert_true(clawt_team_tag_is_valid(info->name));
        g_assert_true(clawt_team_tag_lookup(info->name) == info);
        /* the docs' table is the table, not a copy that drifts */
        g_assert_nonnull(strstr(doc, row));
    }
    g_assert_null(clawt_team_tag_lookup("acme:night-shift"));
}

/* The first team in the list keeps a unique tag, and the warning says so. */
static void
test_find_by_tag_and_warnings(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "teams:\n"
        "  - id: helpers\n    order: 1\n    tags: [ephemeral, acme:night]\n"
        "  - id: temps\n    order: 2\n    tags: [ephemeral]\n"
        "  - id: odd\n    order: 3\n    tags: [Not-A-Tag]\n", &error);
    g_auto(GStrv) warnings = NULL;
    g_autofree gchar *found = NULL;
    g_autofree gchar *none = NULL;
    gboolean duplicate = FALSE;
    gboolean malformed = FALSE;
    gsize i;

    g_assert_no_error(error);
    found = clawt_team_find_by_tag(config, CLAWT_TEAM_TAG_EPHEMERAL);
    g_assert_cmpstr(found, ==, "helpers");
    none = clawt_team_find_by_tag(config, "office-custodial");
    g_assert_null(none);

    g_assert_false(clawt_team_validate_fleet(config, &warnings));
    for (i = 0; warnings != NULL && warnings[i] != NULL; i++) {
        if (strstr(warnings[i], "'helpers' keeps it") != NULL &&
            strstr(warnings[i], "'temps'") != NULL)
            duplicate = TRUE;
        if (strstr(warnings[i], "'Not-A-Tag'") != NULL)
            malformed = TRUE;
    }
    g_assert_true(duplicate);
    g_assert_true(malformed);
}

/* ── Names ──────────────────────────────────────────────────────── */

static gboolean
taken_in(const gchar *name, gpointer user_data)
{
    return g_hash_table_contains(user_data, name);
}

static void
test_names(void)
{
    g_autoptr(GRand) a = g_rand_new_with_seed(42);
    g_autoptr(GRand) b = g_rand_new_with_seed(42);
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                       g_free, NULL);
    g_autofree gchar *first = clawt_ephemeral_name_generate(a, NULL, NULL);
    g_autofree gchar *again = clawt_ephemeral_name_generate(b, NULL, NULL);
    guint i;

    /* reproducible from a seed, and always an id */
    g_assert_cmpstr(first, ==, again);
    g_assert_cmpuint(clawt_ephemeral_name_pair_count(), >, 1000);

    for (i = 0; i < 300; i++) {
        gchar *name = clawt_ephemeral_name_generate(a, taken_in, seen);

        g_assert_true(clawt_is_valid_id(name));
        g_assert_nonnull(strchr(name, '-'));
        g_assert_false(g_hash_table_contains(seen, name));
        g_hash_table_add(seen, name);
    }
}

/* ── What a helper does not inherit ─────────────────────────────── */

/*
 * A parent with everything a helper must not take: it starts with the
 * daemon (explicitly, and through defaults.autostart for the second
 * parent), runs on a shared container, and its libreclaw passthrough
 * carries startup steps, a schedule, a heartbeat and a channel -- next
 * to a guardian hook, a prompt suffix and an env a helper does keep.
 */
static const gchar INHERIT_YAML[] =
    "defaults:\n"
    "  autostart: true\n"
    "computers:\n"
    "  - id: box\n"
    "    type: container\n"
    "agents:\n"
    "  - id: lead\n"
    "    prompt_suffix: \"Cite your sources.\"\n"
    "    env:\n"
    "      LANG: C.UTF-8\n"
    "    runtime:\n"
    "      autostart: true\n"
    "    computer:\n"
    "      use: box\n"
    "    libreclaw:\n"
    "      hooks:\n"
    "        enabled: true\n"
    "        session_start:\n"
    "          - \"echo read the board\"\n"
    "        guardian:\n"
    "          - \"echo check\"\n"
    "      cron:\n"
    "        - schedule: \"0 9 * * *\"\n"
    "          prompt: \"standup\"\n"
    "      heartbeat:\n"
    "        enabled: true\n"
    "      channels:\n"
    "        webhook:\n"
    "          endpoints:\n"
    "            - path: \"/lead\"\n"
    "      logging:\n"
    "        level: debug\n"
    "  - id: quiet\n";

/* Everything ephemeral_strip_inherited() promises, on @helper. */
static void
assert_inherits_nothing_it_should_not(ClawtAgentConfig *helper)
{
    g_assert_nonnull(helper);

    /* Never starts with the daemon, whatever the parent or defaults say. */
    g_assert_false(clawt_agent_config_get_boolean(helper, "runtime.autostart"));

    /* Never on the parent's shared machine. */
    g_assert_false(clawt_agent_config_has_key(helper, "computer.use"));
    g_assert_cmpstr(clawt_agent_config_get_string(helper, "computer.type"),
                    ==, "none");

    /* Never the parent's startup steps, schedule or channels... */
    g_assert_false(clawt_agent_config_has_key(helper,
                                              "libreclaw.hooks.session_start"));
    g_assert_false(clawt_agent_config_has_key(helper, "libreclaw.cron"));
    g_assert_false(clawt_agent_config_has_key(helper, "libreclaw.heartbeat"));
    g_assert_false(clawt_agent_config_has_key(helper, "libreclaw.channels"));

    /* ...but every restriction and how it runs, never less than the parent. */
    g_assert_true(clawt_agent_config_has_key(helper, "libreclaw.hooks.guardian"));
    g_assert_cmpstr(clawt_agent_config_get_string(helper,
                                                  "libreclaw.hooks.enabled"),
                    ==, "true");
    g_assert_cmpstr(clawt_agent_config_get_string(helper,
                                                  "libreclaw.logging.level"),
                    ==, "debug");
    g_assert_cmpstr(clawt_agent_config_get_string(helper, "prompt_suffix"),
                    ==, "Cite your sources.");
    g_assert_true(clawt_agent_config_has_key(helper, "env.LANG"));
}

/*
 * The copy a spawn makes.  The drop list named a top-level `autostart`
 * the schema has never had, so a helper of an autostarting parent
 * autostarted; and `computer.use`, copied with the rest of `computer`,
 * shadowed the type the spawn chose, so a helper of a parent on a
 * shared container ran in that container.
 */
static void
test_spawn_copy_strips_inherited(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *helper;
    ClawtAgentConfig *second;
    ClawtAgentConfig *parent;

    config = clawt_config_load_from_string(INHERIT_YAML, &error);
    g_assert_no_error(error);

    helper = clawt_config_add_ephemeral_agent(config, "turbo-narwhal", "lead",
                                              &error);
    g_assert_no_error(error);
    assert_inherits_nothing_it_should_not(helper);

    /* The parent is untouched: the copy is what changed. */
    parent = clawt_config_get_agent(config, "lead");
    g_assert_true(clawt_agent_config_get_boolean(parent, "runtime.autostart"));
    g_assert_cmpstr(clawt_agent_config_get_string(parent, "computer.use"),
                    ==, "box");
    g_assert_cmpstr(clawt_agent_config_get_string(parent, "computer.type"),
                    ==, "container");
    g_assert_true(clawt_agent_config_has_key(parent,
                                             "libreclaw.hooks.session_start"));

    /*
     * Nor what only a helper has, from a parent that is one: each name
     * is taken out while the members are being listed (VENTURE #1030).
     */
    clawt_agent_config_set_ephemeral_string(helper, "parent", "other");
    clawt_agent_config_set_ephemeral_string(helper, "purpose", "a chore");
    clawt_agent_config_set_ephemeral_string(helper, "expires", "1");
    second = clawt_config_add_ephemeral_agent(config, "third-helper",
                                              "turbo-narwhal", &error);
    g_assert_no_error(error);
    g_assert_null(clawt_agent_config_get_ephemeral_string(second, "parent"));
    g_assert_null(clawt_agent_config_get_ephemeral_string(second, "purpose"));
    g_assert_null(clawt_agent_config_get_ephemeral_string(second, "expires"));
    /* Adding one reads the agents again, so it is looked up again. */
    helper = clawt_config_get_agent(config, "turbo-narwhal");
    g_assert_cmpstr(clawt_agent_config_get_ephemeral_string(helper, "parent"),
                    ==, "other");

    /* defaults.autostart reaches a copy with no key; false is written. */
    helper = clawt_config_add_ephemeral_agent(config, "feral-kazoo", "quiet",
                                              &error);
    g_assert_no_error(error);
    g_assert_true(clawt_agent_config_get_boolean(
        clawt_config_get_agent(config, "quiet"), "runtime.autostart"));
    g_assert_false(clawt_agent_config_get_boolean(helper, "runtime.autostart"));
}

/*
 * The store is read through the same strip, so a helper saved by a
 * release that kept these is put right on the next start rather than
 * carrying them for as long as it lives.
 */
static void
test_restored_entry_strips_inherited(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) skipped = g_ptr_array_new_with_free_func(g_free);
    ClawtAgentConfig *helper;
    static const gchar STORE[] =
        "ephemeral:\n"
        "  - id: quantum-pickle\n"
        "    ephemeral_parent: lead\n"
        "    description: reads the logs\n"
        "    runtime:\n"
        "      autostart: true\n"
        "    computer:\n"
        "      use: box\n"
        "    libreclaw:\n"
        "      hooks:\n"
        "        enabled: true\n"
        "        session_start:\n"
        "          - \"echo read the board\"\n"
        "        guardian:\n"
        "          - \"echo check\"\n"
        "      cron:\n"
        "        - schedule: \"0 9 * * *\"\n"
        "          prompt: \"standup\"\n"
        "      heartbeat:\n"
        "        enabled: true\n"
        "      channels:\n"
        "        webhook:\n"
        "          endpoints:\n"
        "            - path: \"/lead\"\n"
        "      logging:\n"
        "        level: debug\n"
        "    prompt_suffix: \"Cite your sources.\"\n"
        "    env:\n"
        "      LANG: C.UTF-8\n";

    config = clawt_config_load_from_string(INHERIT_YAML, &error);
    g_assert_no_error(error);

    g_assert_cmpuint(clawt_config_ephemeral_load(config, STORE, skipped), ==, 1);
    g_assert_cmpuint(skipped->len, ==, 0);

    helper = clawt_config_get_agent(config, "quantum-pickle");
    assert_inherits_nothing_it_should_not(helper);

    /* What the entry is stays: its id, its parent, its brief. */
    g_assert_true(clawt_agent_config_is_ephemeral(helper));
    g_assert_cmpstr(clawt_agent_config_get_string(helper, "description"), ==,
                    "reads the logs");
}

/* A scratch copy, the other copy with the same dead `autostart` entry. */
static void
test_scratch_copy_never_autostarts(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-scratch-XXXXXX", NULL);
    ClawtAgentConfig *scratch;

    config = clawt_config_load_from_string(INHERIT_YAML, &error);
    g_assert_no_error(error);

    scratch = clawt_config_add_scratch_agent(config, "lead-test", "lead",
                                             "summarise", dir, &error);
    g_assert_no_error(error);
    g_assert_nonnull(scratch);
    g_assert_false(clawt_agent_config_get_boolean(scratch, "runtime.autostart"));

    clawt_test_remove_tree(dir);
}

/* ── The daemon ─────────────────────────────────────────────────── */

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    GMainContext *context;
    ClawtDaemon  *daemon;
    gboolean      start_helpers;  /* only against a libreclaw that is not there */
    guint         retry_ms;
} DaemonFixture;

/* Set before the start, which is where restored helpers are started. */
static void
daemon_start(DaemonFixture *fixture)
{
    g_autoptr(GError) error = NULL;

    fixture->context = g_main_context_new();
    fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
    fixture->daemon->ephemeral_no_start = !fixture->start_helpers;
    fixture->daemon->ephemeral_retry_ms = fixture->retry_ms;
    clawt_daemon_start(fixture->daemon, &error);
    g_assert_no_error(error);
}

static void
daemon_stop(DaemonFixture *fixture)
{
    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);
    while (g_main_context_iteration(fixture->context, FALSE))
        ;
    g_clear_pointer(&fixture->context, g_main_context_unref);
}

/*
 * @no_libreclaw: every start fails at once, because the binary is not
 * there -- the hermetic stand-in for a container whose start timed out.
 */
static void
daemon_setup_full(DaemonFixture *fixture, gint per_parent,
                  gboolean no_libreclaw)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = NULL;

    fixture->dir = g_dir_make_tmp("clawt-ephemeral-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
        "  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n%s"
        "orchestration:\n  ephemeral_max_per_parent: %d\n"
        "teams:\n  - id: core\n"
        "agents:\n"
        "  - id: chief\n    chief_of_staff: true\n    runtime:\n      autostart: false\n"
        "  - id: kudu\n    team: core\n    team_role: member\n"
        "    tools:\n      ephemeral: true\n    runtime:\n      autostart: false\n"
        "  - id: oryx\n    team: core\n    runtime:\n      autostart: false\n",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir,
        no_libreclaw ? "  libreclaw_binary: \"/nonexistent/clawt-test/libreclaw\"\n"
                     : "",
        per_parent);
    g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, &error));
    daemon_start(fixture);
}

static void
daemon_setup(DaemonFixture *fixture, gint per_parent)
{
    daemon_setup_full(fixture, per_parent, FALSE);
}

static void
daemon_teardown(DaemonFixture *fixture)
{
    daemon_stop(fixture);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
    g_free(fixture->config_path);
}

static JsonObject *
args_of(const gchar *json)
{
    g_autoptr(JsonParser) parser = json_parser_new();

    g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
    return json_object_ref(json_node_get_object(json_parser_get_root(parser)));
}

static gchar *
spawn(DaemonFixture *fixture, const gchar *parent, const gchar *json, GError **error)
{
    g_autoptr(JsonObject) args = args_of(json);

    return clawt_daemon_ephemeral_spawn(fixture->daemon, parent, args, error);
}

static ClawtAgentConfig *
agent(DaemonFixture *fixture, const gchar *id)
{
    return clawt_config_get_agent(fixture->daemon->config, id);
}

/* The chief may by default; a member only when told; a helper never. */
static void
test_permission_defaults(void)
{
    DaemonFixture fixture = { 0 };
    ClawtMcpTools *tools;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;

    daemon_setup(&fixture, 5);
    tools = fixture.daemon->mcp_tools;

    g_assert_true(clawt_agent_config_get_boolean(agent(&fixture, "chief"),
                                                 "tools.ephemeral"));
    g_assert_false(clawt_agent_config_get_boolean(agent(&fixture, "oryx"),
                                                  "tools.ephemeral"));
    g_assert_true(clawt_mcp_tools_is_permitted(tools, "chief", "clawtilla_ephemeral_spawn"));
    g_assert_true(clawt_mcp_tools_is_permitted(tools, "kudu", "clawtilla_ephemeral_spawn"));
    g_assert_false(clawt_mcp_tools_is_permitted(tools, "oryx", "clawtilla_ephemeral_spawn"));
    g_assert_false(clawt_mcp_tools_is_permitted(tools, "oryx", "clawtilla_ephemeral_reap"));

    child = spawn(&fixture, "chief", "{\"description\":\"reads the logs\"}", &error);
    g_assert_no_error(error);
    g_assert_false(clawt_mcp_tools_is_permitted(tools, child, "clawtilla_ephemeral_spawn"));
    g_assert_false(clawt_agent_config_get_boolean(agent(&fixture, child),
                                                  "tools.manage_fleet"));

    /* oryx was never allowed and has none; still refused at the call */
    g_clear_pointer(&child, g_free);
    child = spawn(&fixture, "oryx", "{\"description\":\"x\"}", &error);
    g_assert_null(child);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);

    daemon_teardown(&fixture);
}

/* A spawn makes the team, records the parent, and is listed as such. */
static void
test_spawn_records_and_lists(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;
    g_autofree gchar *team = NULL;
    g_autofree gchar *store = NULL;
    g_autofree gchar *saved = NULL;
    g_autofree gchar *file = NULL;
    ClawtAgentConfig *config;

    daemon_setup(&fixture, 5);
    child = spawn(&fixture, "kudu",
                  "{\"description\":\"sorts the bug list\",\"name\":\"wobbly-yak\"}",
                  &error);
    g_assert_no_error(error);
    g_assert_cmpstr(child, ==, "wobbly-yak");

    config = agent(&fixture, child);
    g_assert_nonnull(config);
    g_assert_true(clawt_agent_config_is_ephemeral(config));
    g_assert_cmpstr(clawt_agent_config_get_ephemeral_string(config, "parent"), ==, "kudu");
    team = clawt_team_find_by_tag(fixture.daemon->config, CLAWT_TEAM_TAG_EPHEMERAL);
    g_assert_nonnull(team);
    g_assert_cmpstr(clawt_agent_config_get_string(config, "team"), ==, team);
    g_assert_cmpstr(clawt_agent_config_get_string(config, "description"), ==,
                    "sorts the bug list");

    /* a member parent may assign to its own helper, and only it */
    g_assert_true(clawt_team_may_assign(agent(&fixture, "kudu"), config, NULL));
    g_assert_false(clawt_team_may_assign(agent(&fixture, "oryx"), config, NULL));

    /* the store holds it; clawtilla.yaml never does */
    store = g_build_filename(fixture.dir, "state", "ephemeral.yaml", NULL);
    clawt_store_writer_flush_removals();   /* written there (VENTURE #416) */
    g_assert_true(g_file_get_contents(store, &saved, NULL, NULL));
    g_assert_nonnull(strstr(saved, "wobbly-yak"));
    g_assert_true(g_file_get_contents(fixture.config_path, &file, NULL, NULL));
    g_assert_null(strstr(file, "wobbly-yak"));
    g_assert_nonnull(strstr(file, CLAWT_TEAM_TAG_EPHEMERAL));

    /* the ephemeral team has no lead and is not warned about for it */
    {
        g_auto(GStrv) warnings = NULL;
        gsize i;

        clawt_team_validate_fleet(fixture.daemon->config, &warnings);
        for (i = 0; warnings != NULL && warnings[i] != NULL; i++)
            g_assert_null(strstr(warnings[i], team));
    }

    /* a name already in use is refused, not suffixed */
    g_clear_pointer(&child, g_free);
    child = spawn(&fixture, "chief", "{\"description\":\"x\",\"name\":\"oryx\"}", &error);
    g_assert_null(child);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS);

    daemon_teardown(&fixture);
}

/*
 * VENTURE #416: a spawn rewrote ephemeral.yaml and scaffolded the
 * helper's workspace on the daemon's context.  With the store writer
 * slowed, the spawn returns in less than one slow job and the file does
 * not name the helper yet; after a flush it does.
 *
 * clawt-test: serial /ephemeral/spawn-writes-off-the-loop
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_spawn_writes_off_the_loop(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;
    g_autofree gchar *store = NULL;
    g_autofree gchar *saved = NULL;
    gint64 start;
    gint64 took;

    daemon_setup(&fixture, 5);
    store = g_build_filename(fixture.dir, "state", "ephemeral.yaml", NULL);
    clawt_store_writer_flush_removals();

    clawt_store_writer_set_delay(200);
    start = g_get_monotonic_time();
    child = spawn(&fixture, "kudu",
                  "{\"description\":\"slow disk\",\"name\":\"patient-yak\"}",
                  &error);
    took = g_get_monotonic_time() - start;
    g_assert_no_error(error);
    g_assert_cmpstr(child, ==, "patient-yak");
    g_assert_cmpint(took, <, 200 * 1000);
    if (g_file_get_contents(store, &saved, NULL, NULL))
        g_assert_null(strstr(saved, "patient-yak"));
    g_clear_pointer(&saved, g_free);

    clawt_store_writer_set_delay(0);
    clawt_store_writer_flush_removals();
    g_assert_true(g_file_get_contents(store, &saved, NULL, NULL));
    g_assert_nonnull(strstr(saved, "patient-yak"));

    daemon_teardown(&fixture);
}

/* Never more computer than the parent, and the per-parent limit holds. */
static void
test_limits_and_computer(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *host = NULL;

    daemon_setup(&fixture, 1);

    host = spawn(&fixture, "chief", "{\"description\":\"x\",\"computer\":\"host\"}", &error);
    g_assert_null(host);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);

    /* a provider no agent can run on makes no helper (VENTURE #1023) */
    {
        GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
        g_autofree gchar *none = spawn(
            &fixture, "chief",
            "{\"description\":\"x\",\"provider\":\"openai\"}", &error);

        g_log_set_always_fatal(fatal);
        g_assert_null(none);
        g_assert_nonnull(error);
        g_assert_nonnull(strstr(error->message, "opencode"));
        g_clear_error(&error);
    }

    first = spawn(&fixture, "chief", "{\"description\":\"one\"}", &error);
    g_assert_no_error(error);
    second = spawn(&fixture, "chief", "{\"description\":\"two\"}", &error);
    g_assert_null(second);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);
    /* the refusal names the helper holding the room */
    g_assert_nonnull(strstr(error->message, first));

    daemon_teardown(&fixture);
}

/*
 * A helper is never more than its parent (#1030, #1034): not on a CLI
 * whose own tools the parent's action rules do not reach, and not in a
 * container, which has podman's network, when the parent has only the gate
 * or none.  Each refusal is before anything was made, and names its cause.
 */
static void
test_never_more_than_its_parent(void)
{
    static const struct {
        const gchar *parent;
        const gchar *args;
        const gchar *refused;   /* NULL: made */
    } cases[] = {
        { "ruled", "{\"description\":\"x\",\"provider\":\"codex-cli\"}",
          "Bash=deny" },
        { "ruled", "{\"description\":\"x\",\"provider\":\"claude-tmux\"}", NULL },
        { "ruled", "{\"description\":\"x\"}", NULL },
        /* a class reaches the CLI's tools as well as a name does */
        { "classed", "{\"description\":\"x\",\"provider\":\"grok-build\"}",
          "exec=ask" },
        /* a rule about clawtilla's own tools holds on every CLI */
        { "loose", "{\"description\":\"x\",\"provider\":\"codex-cli\"}", NULL },
        /* already on a CLI the rules do not reach: nothing is lost */
        { "coder", "{\"description\":\"x\",\"provider\":\"codex-cli\"}", NULL },
        { "gated", "{\"description\":\"x\",\"computer\":\"container\"}",
          "runtime.network" },
        { "gated", "{\"description\":\"x\"}", NULL },
        { "offline", "{\"description\":\"x\",\"computer\":\"container\"}",
          "allow_network" },
        { "loose", "{\"description\":\"x\",\"computer\":\"container\"}", NULL },
        { "boxed", "{\"description\":\"x\",\"computer\":\"container\"}", NULL },
    };
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = NULL;
    guint i;

    fixture.dir = g_dir_make_tmp("clawt-ephemeral-XXXXXX", NULL);
    fixture.config_path = g_build_filename(fixture.dir, "config.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
        "  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "orchestration:\n  ephemeral_max_fleet: 20\n"
        "agents:\n"
        "  - id: ruled\n    tools: {ephemeral: true}\n"
        "    model: {provider: claude-code}\n"
        "    policy: {rules: [\"Bash=deny\"]}\n"
        "  - id: classed\n    tools: {ephemeral: true}\n"
        "    model: {provider: claude-code}\n"
        "    policy: {rules: [\"exec=ask\"]}\n"
        "  - id: loose\n    tools: {ephemeral: true}\n"
        "    model: {provider: claude-code}\n"
        "    policy: {rules: [\"clawtilla_delegate=ask\"]}\n"
        "    computer: {type: host, host: {confine: bwrap, "
                         "confirm_host_control: true, allow_network: true}}\n"
        "  - id: coder\n    tools: {ephemeral: true}\n"
        "    model: {provider: grok-build}\n"
        "    policy: {rules: [\"Bash=deny\"]}\n"
        "  - id: gated\n    tools: {ephemeral: true}\n"
        "    runtime: {confine: bwrap, network: gated}\n"
        "    computer: {type: host, host: {confine: bwrap, "
                         "confirm_host_control: true}}\n"
        "  - id: offline\n    tools: {ephemeral: true}\n"
        "    computer: {type: host, host: {confine: bwrap, "
                         "confirm_host_control: true, allow_network: false}}\n"
        "  - id: boxed\n    tools: {ephemeral: true}\n"
        "    runtime: {confine: bwrap, network: gated}\n"
        "    computer: {type: container}\n",
        fixture.dir, fixture.dir, fixture.dir, fixture.dir);
    g_assert_true(g_file_set_contents(fixture.config_path, yaml, -1, &error));
    daemon_start(&fixture);

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree gchar *id = spawn(&fixture, cases[i].parent, cases[i].args,
                                     &error);

        g_test_message("%s %s: %s", cases[i].parent, cases[i].args,
                       error != NULL ? error->message : "made");
        if (cases[i].refused == NULL) {
            g_assert_no_error(error);
            g_assert_nonnull(id);
            continue;
        }
        g_assert_null(id);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
        g_assert_nonnull(strstr(error->message, cases[i].refused));
        g_clear_error(&error);
    }

    daemon_teardown(&fixture);
}

static gboolean
is_up(ClawtAgent *helper)
{
    ClawtAgentState state = clawt_agent_get_state(helper);

    return state == CLAWT_AGENT_STATE_RUNNING ||
           state == CLAWT_AGENT_STATE_STARTING;
}

/*
 * And stays no more: a helper an older release made, and one whose parent
 * was tightened after it was made, are judged as a new one is (#1030,
 * #1034).  A rule the parent has now is the helper's too, at once.
 */
static void
test_no_more_than_its_parent_later(void)
{
    static const gchar STORE[] =
        "ephemeral:\n"
        "  - id: old-coder\n    ephemeral_parent: lead\n"
        "    model: {provider: codex-cli}\n"
        "  - id: old-boxer\n    ephemeral_parent: walled\n"
        "    model: {provider: claude-code}\n"
        "    runtime: {confine: bwrap, network: gated}\n"
        "    computer: {type: container}\n"
        "  - id: old-roamer\n    ephemeral_parent: walled\n"
        "    model: {provider: claude-code}\n"
        "  - id: old-free\n    ephemeral_parent: free\n"
        "    model: {provider: codex-cli}\n"
        "  - id: old-fine\n    ephemeral_parent: lead\n"
        "    model: {provider: claude-code}\n";
    static const struct {
        const gchar *id;
        const gchar *said;   /* NULL: may start */
    } cases[] = {
        { "old-coder", "Bash=deny" },
        { "old-boxer", "runtime.network" },
        { "old-roamer", "runtime.network" },
        { "old-fine", NULL },
        { "lead", NULL },
    };
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *state = NULL;
    g_autofree gchar *store = NULL;
    g_autofree gchar *rule = NULL;
    guint i;

    fixture.dir = g_dir_make_tmp("clawt-ephemeral-XXXXXX", NULL);
    fixture.config_path = g_build_filename(fixture.dir, "config.yaml", NULL);
    state = g_build_filename(fixture.dir, "state", NULL);
    store = g_build_filename(state, "ephemeral.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
        "  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n  autostart: false\n"
        "agents:\n"
        "  - id: lead\n    tools: {ephemeral: true}\n"
        "    model: {provider: claude-code}\n"
        "    policy: {rules: [\"Bash=deny\"]}\n"
        "  - id: free\n    tools: {ephemeral: true}\n"
        "    model: {provider: claude-code}\n"
        "  - id: walled\n    tools: {ephemeral: true}\n"
        "    model: {provider: claude-code}\n"
        "    runtime: {confine: bwrap, network: gated}\n"
        "    computer: {type: host, host: {confine: bwrap, "
                         "confirm_host_control: true}}\n",
        fixture.dir, fixture.dir, fixture.dir, fixture.dir);
    g_assert_true(g_file_set_contents(fixture.config_path, yaml, -1, &error));
    g_assert_cmpint(g_mkdir(state, 0700), ==, 0);
    g_assert_true(g_file_set_contents(store, STORE, -1, &error));
    daemon_start(&fixture);

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        gboolean refused;

        g_assert_nonnull(agent(&fixture, cases[i].id));
        refused = clawt_daemon_ephemeral_refusal(fixture.daemon, cases[i].id,
                                                 &error);
        g_test_message("%s: %s", cases[i].id,
                       error != NULL ? error->message : "may start");
        g_assert_true(refused == (cases[i].said != NULL));
        if (!refused)
            continue;
        g_assert_nonnull(strstr(error->message, cases[i].said));
        g_clear_error(&error);

        /* The start itself says so, and makes nothing. */
        g_assert_false(clawt_daemon_start_agent(fixture.daemon, cases[i].id,
                                                &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
        g_assert_nonnull(strstr(error->message, cases[i].said));
        g_clear_error(&error);
    }

    /* The helper has no rule of its own, and the parent's holds. */
    g_assert_cmpint(clawt_policy_mode_for(agent(&fixture, "old-fine"), "Bash",
                                          CLAWT_ACTION_EXEC, &rule), ==,
                    CLAWT_POLICY_DENY);
    g_assert_cmpstr(rule, ==, "Bash=deny");
    g_assert_true(clawt_policy_agent_has_rules(agent(&fixture, "old-fine")));

    /* A change while one is up stops it. */
    {
        ClawtAgent *helper;
        GLogLevelFlags fatal;
        g_autofree gchar *script = g_build_filename(fixture.dir, "claw", NULL);
        g_autoptr(JsonNode) request = NULL;
        g_autoptr(JsonNode) reply = NULL;

        g_assert_true(g_file_set_contents(script,
            "#!/bin/sh\ntrap 'kill $(jobs -p); exit 0' TERM INT\n"
            "sleep 120 &\nwait\n", -1, NULL));
        g_assert_cmpint(g_chmod(script, 0700), ==, 0);
        clawt_daemon_set_libreclaw_binary(fixture.daemon, script);
        helper = clawt_agent_manager_get(fixture.daemon->agents, "old-free");
        g_assert_nonnull(helper);
        g_assert_true(clawt_daemon_start_agent(fixture.daemon, "old-free",
                                               &error));
        g_assert_no_error(error);
        clawt_daemon_ephemeral_judge(fixture.daemon, NULL);
        g_assert_true(is_up(helper));

        /* It says so as a warning, which here is wanted; no worse is. */
        fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK |
                                       G_LOG_LEVEL_CRITICAL);
        request = clawt_ipc_request_new("agent.set", "1");
        json_object_set_member(json_node_get_object(request), "payload",
            clawt_ipc_payload_new("agent", "free", "key", "policy.rules",
                                  "value", "Bash=deny", NULL));
        reply = clawt_daemon_handle_request(fixture.daemon, request);
        g_assert_false(clawt_ipc_frame_is_error(reply));

        /* and the reply says which, as every client shows it */
        {
            guint refused = 1;
            g_autofree gchar *text = clawt_ipc_reply_refusal_text(
                json_object_get_member(json_node_get_object(reply), "payload"),
                &refused);

            g_test_message("%s", text);
            g_assert_nonnull(text);
            g_assert_true(g_str_has_prefix(text,
                "The helper old-free was stopped: "));
            g_assert_nonnull(strstr(text, "Bash=deny"));
            g_assert_null(strstr(text, "old-coder"));
            g_assert_cmpuint(refused, ==, 0);
        }
        for (i = 0; i < 1000 && is_up(helper); i++) {
            g_main_context_iteration(fixture.context, FALSE);
            g_usleep(10 * 1000);
        }
        g_log_set_always_fatal(fatal);
        g_assert_false(is_up(helper));
    }

    daemon_teardown(&fixture);
}

/*
 * The daemon's half: a parent on a shared container gets a helper with
 * no machine by default and a container of its *own* when it asks --
 * never the shared one -- and neither autostarts, before or after a
 * restart.
 */
static void
test_shared_machine_is_not_inherited(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *plain = NULL;
    g_autofree gchar *boxed = NULL;
    guint i;

    fixture.dir = g_dir_make_tmp("clawt-ephemeral-XXXXXX", NULL);
    fixture.config_path = g_build_filename(fixture.dir, "config.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
        "  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "computers:\n  - id: box\n    type: container\n"
        "agents:\n"
        "  - id: chief\n    chief_of_staff: true\n    runtime:\n      autostart: false\n"
        "  - id: lynx\n    tools:\n      ephemeral: true\n"
        "    computer:\n      use: box\n"
        "    libreclaw:\n      hooks:\n        enabled: true\n"
        "        session_start:\n          - \"echo read the board\"\n",
        fixture.dir, fixture.dir, fixture.dir, fixture.dir);
    g_assert_true(g_file_set_contents(fixture.config_path, yaml, -1, &error));
    daemon_start(&fixture);

    plain = spawn(&fixture, "lynx", "{\"description\":\"reads\"}", &error);
    g_assert_no_error(error);
    boxed = spawn(&fixture, "lynx",
                  "{\"description\":\"builds\",\"computer\":\"container\"}",
                  &error);
    g_assert_no_error(error);

    for (i = 0; i < 2; i++) {
        ClawtAgentConfig *a = agent(&fixture, plain);
        ClawtAgentConfig *b = agent(&fixture, boxed);

        g_assert_nonnull(a);
        g_assert_nonnull(b);
        g_assert_false(clawt_agent_config_has_key(a, "computer.use"));
        g_assert_false(clawt_agent_config_has_key(b, "computer.use"));
        g_assert_cmpstr(clawt_agent_config_get_string(a, "computer.type"), ==,
                        "none");
        g_assert_cmpstr(clawt_agent_config_get_string(b, "computer.type"), ==,
                        "container");
        g_assert_false(clawt_agent_config_get_boolean(a, "runtime.autostart"));
        g_assert_false(clawt_agent_config_get_boolean(b, "runtime.autostart"));
        g_assert_false(clawt_agent_config_has_key(
            a, "libreclaw.hooks.session_start"));

        /* The parent keeps its machine. */
        g_assert_cmpstr(clawt_agent_config_get_string(agent(&fixture, "lynx"),
                                                      "computer.use"),
                        ==, "box");

        /* And again after the store has been written and read back. */
        if (i == 0) {
            daemon_stop(&fixture);
            daemon_start(&fixture);
        }
    }

    daemon_teardown(&fixture);
}

/* Only the parent or the operator; open work needs force. */
static void
test_reap_rules(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;
    g_autofree gchar *workspace = NULL;
    ClawtTask *task;

    daemon_setup(&fixture, 5);
    child = spawn(&fixture, "kudu", "{\"description\":\"x\"}", &error);
    g_assert_no_error(error);
    workspace = clawt_agent_config_get_workspace(agent(&fixture, child));
    /* scaffolded by the render worker (VENTURE #416): after it has run */
    clawt_daemon_render_flush(fixture.daemon);
    g_assert_true(g_file_test(workspace, G_FILE_TEST_IS_DIR));

    g_assert_false(clawt_daemon_ephemeral_reap(fixture.daemon, "chief", child,
                                               FALSE, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);

    task = clawt_task_manager_create(fixture.daemon->tasks, "kudu", child,
                                     "do the thing", NULL, &error);
    g_assert_no_error(error);
    g_assert_false(clawt_daemon_ephemeral_reap(fixture.daemon, "kudu", child,
                                               FALSE, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE);
    g_assert_nonnull(strstr(error->message, clawt_task_get_id(task)));
    g_clear_error(&error);

    g_assert_true(clawt_daemon_ephemeral_reap(fixture.daemon, "kudu", child,
                                              TRUE, &error));
    g_assert_no_error(error);
    g_assert_null(agent(&fixture, child));
    g_assert_false(g_file_test(workspace, G_FILE_TEST_EXISTS));

    daemon_teardown(&fixture);
}

/*
 * A reload straight after a spawn keeps the helper.  Its store is written
 * on the store writer, and a reload used to read that store back -- before
 * the write had landed, under load, so the helper vanished from the
 * running fleet (VENTURE #426).  The writer is slowed so the write is
 * certainly still queued when the reload runs.
 */
static void
test_reload_before_the_store_lands(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;

    daemon_setup(&fixture, 5);
    clawt_store_writer_set_delay(300);
    child = spawn(&fixture, "kudu", "{\"description\":\"x\"}", &error);
    g_assert_no_error(error);

    g_assert_true(clawt_daemon_reload(fixture.daemon, &error));
    g_assert_no_error(error);
    g_assert_nonnull(agent(&fixture, child));
    g_assert_true(clawt_agent_config_is_ephemeral(agent(&fixture, child)));

    clawt_store_writer_set_delay(0);
    clawt_store_writer_flush_removals();
    daemon_teardown(&fixture);
}

/* A reload and a restart both keep it; removing the parent hands it on. */
static void
test_persists_and_reparents(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;
    g_autoptr(JsonNode) frame = NULL;
    g_autoptr(JsonNode) reply = NULL;

    daemon_setup(&fixture, 5);
    child = spawn(&fixture, "kudu", "{\"description\":\"x\"}", &error);
    g_assert_no_error(error);

    g_assert_true(clawt_daemon_reload(fixture.daemon, &error));
    g_assert_no_error(error);
    g_assert_nonnull(agent(&fixture, child));
    g_assert_true(clawt_agent_config_is_ephemeral(agent(&fixture, child)));

    daemon_stop(&fixture);
    daemon_start(&fixture);
    g_assert_nonnull(agent(&fixture, child));
    g_assert_nonnull(clawt_agent_manager_get(fixture.daemon->agents, child));

    frame = clawt_ipc_request_new("agent.remove", "t1");
    {
        g_autoptr(JsonBuilder) builder = json_builder_new();

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "agent");
        json_builder_add_string_value(builder, "kudu");
        json_builder_end_object(builder);
        clawt_ipc_frame_set_payload(frame, json_builder_get_root(builder));
    }
    reply = clawt_daemon_handle_request(fixture.daemon, frame);
    g_assert_false(clawt_ipc_frame_is_error(reply));
    g_assert_cmpstr(clawt_agent_config_get_ephemeral_string(agent(&fixture, child),
                                                            "parent"), ==, "chief");

    daemon_teardown(&fixture);
}

/*
 * Finished and idle earns one reminder after the configured hours, and
 * new work clears the record so the next finish is reminded afresh.
 */
static void
test_reminder_once(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;
    ClawtAgentConfig *config;
    ClawtTask *task;
    gint64 now = 1800000000;

    daemon_setup(&fixture, 5);
    child = spawn(&fixture, "kudu", "{\"description\":\"x\"}", &error);
    g_assert_no_error(error);
    config = agent(&fixture, child);

    /* no work yet is not "done" */
    clawt_daemon_ephemeral_sweep(fixture.daemon, now);
    g_assert_null(clawt_agent_config_get_ephemeral_string(config, "done_at"));

    task = clawt_task_manager_create(fixture.daemon->tasks, "kudu", child,
                                     "do it", NULL, &error);
    g_assert_no_error(error);
    g_assert_true(clawt_task_manager_start(fixture.daemon->tasks,
                                           clawt_task_get_id(task)));
    g_assert_true(clawt_task_manager_complete(fixture.daemon->tasks,
                                              clawt_task_get_id(task), "done"));

    clawt_daemon_ephemeral_sweep(fixture.daemon, now);
    g_assert_nonnull(clawt_agent_config_get_ephemeral_string(config, "done_at"));
    g_assert_null(clawt_agent_config_get_ephemeral_string(config, "reminded_at"));

    /* not yet: an hour short of the default 24 */
    clawt_daemon_ephemeral_sweep(fixture.daemon, now + 23 * 3600);
    g_assert_null(clawt_agent_config_get_ephemeral_string(config, "reminded_at"));

    clawt_daemon_ephemeral_sweep(fixture.daemon, now + 25 * 3600);
    g_assert_nonnull(clawt_agent_config_get_ephemeral_string(config, "reminded_at"));

    /* new work clears both, so the next finish is reminded about again */
    task = clawt_task_manager_create(fixture.daemon->tasks, "kudu", child,
                                     "and this", NULL, &error);
    g_assert_no_error(error);
    clawt_daemon_ephemeral_sweep(fixture.daemon, now + 26 * 3600);
    g_assert_null(clawt_agent_config_get_ephemeral_string(config, "done_at"));
    g_assert_null(clawt_agent_config_get_ephemeral_string(config, "reminded_at"));

    daemon_teardown(&fixture);
}

/* ── A helper that will not start (VENTURE #721) ────────────────── */

typedef struct {
    guint tries;      /* "did not start (attempt" */
    guint gave_up;    /* "did not start after" */
} StartWarnings;

/* The start path's own warnings are expected here; the tries are counted. */
static void
count_start_warnings(const gchar *domain, GLogLevelFlags level,
                     const gchar *message, gpointer user_data)
{
    StartWarnings *seen = user_data;

    (void)domain;
    (void)level;

    if (strstr(message, "did not start (attempt") != NULL)
        seen->tries++;
    else if (strstr(message, "did not start after") != NULL)
        seen->gave_up++;
}

static gboolean
on_watchdog(gpointer data)
{
    *(gboolean *)data = TRUE;
    return G_SOURCE_REMOVE;
}

/* Runs the daemon's loop until @task_id is finished, or a minute passes. */
static ClawtTask *
wait_for_finished(DaemonFixture *fixture, const gchar *task_id)
{
    gboolean expired = FALSE;
    GSource *watchdog = g_timeout_source_new_seconds(60);
    ClawtTask *task = NULL;

    g_source_set_callback(watchdog, on_watchdog, &expired, NULL);
    g_source_attach(watchdog, fixture->context);

    while (!expired) {
        task = clawt_task_manager_get(fixture->daemon->tasks, task_id);
        if (task != NULL &&
            clawt_task_state_is_finished(clawt_task_get_state(task)))
            break;
        g_main_context_iteration(fixture->context, TRUE);
    }
    g_source_destroy(watchdog);
    g_source_unref(watchdog);

    g_assert_false(expired);
    return task;
}

/* Whether the parent's own room holds a notice containing @text. */
static gboolean
parent_was_told(DaemonFixture *fixture, const gchar *parent, const gchar *text)
{
    ClawtRoom *room = clawt_room_manager_get_direct(fixture->daemon->rooms,
                                                    "user", parent);
    g_autoptr(GPtrArray) history = NULL;
    guint i;

    if (room == NULL)
        return FALSE;
    history = clawt_room_get_history(room, 0);
    for (i = 0; history != NULL && i < history->len; i++) {
        ClawtMessage *message = g_ptr_array_index(history, i);

        if (strstr(clawt_message_get_body(message), text) != NULL)
            return TRUE;
    }
    return FALSE;
}

/*
 * The defect: a start that failed was logged and left, and the task
 * handed to the helper stayed pending for ever.  It is tried again, the
 * parent is told the first time, and after the last try its open task
 * is failed -- which is what tells the delegator -- and the parent hears
 * the end.
 */
static void
test_a_start_that_fails_is_retried_then_settles(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;
    g_autofree gchar *task_id = NULL;
    StartWarnings seen = { 0 };
    GLogLevelFlags fatal;
    guint handler;
    ClawtTask *task;

    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING |
                                G_LOG_LEVEL_MESSAGE, count_start_warnings,
                                &seen);

    fixture.start_helpers = TRUE;
    fixture.retry_ms = 10;
    daemon_setup_full(&fixture, 5, TRUE);

    child = spawn(&fixture, "kudu", "{\"description\":\"x\"}", &error);
    g_assert_no_error(error);
    task = clawt_task_manager_create(fixture.daemon->tasks, "kudu", child,
                                     "do the thing", NULL, &error);
    g_assert_no_error(error);
    task_id = g_strdup(clawt_task_get_id(task));

    task = wait_for_finished(&fixture, task_id);
    g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_FAILED);
    g_assert_nonnull(strstr(clawt_task_get_reason(task),
                            "could not be started"));

    /* five tries waited for, then the sixth gave up */
    g_assert_cmpuint(seen.tries, ==, 5);
    g_assert_cmpuint(seen.gave_up, ==, 1);
    g_assert_true(parent_was_told(&fixture, "kudu", "did not start"));
    g_assert_true(parent_was_told(&fixture, "kudu",
                                  "could not be started after 6 attempts"));

    /* the helper is still there, for its parent to reap */
    g_assert_nonnull(agent(&fixture, child));

    daemon_teardown(&fixture);
    g_log_remove_handler(G_LOG_DOMAIN, handler);
    g_log_set_always_fatal(fatal);
}

/*
 * And across a restart: helpers are never in the autostart set, so one
 * holding a task was never started again.  One with open work is.
 */
static void
test_a_restart_starts_a_helper_with_work(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *child = NULL;
    g_autofree gchar *task_id = NULL;
    StartWarnings seen = { 0 };
    GLogLevelFlags fatal;
    guint handler;
    ClawtTask *task;

    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING |
                                G_LOG_LEVEL_MESSAGE, count_start_warnings,
                                &seen);

    /* made and handed work while nothing starts it */
    daemon_setup_full(&fixture, 5, TRUE);
    child = spawn(&fixture, "kudu", "{\"description\":\"x\"}", &error);
    g_assert_no_error(error);
    task = clawt_task_manager_create(fixture.daemon->tasks, "kudu", child,
                                     "do the thing", NULL, &error);
    g_assert_no_error(error);
    task_id = g_strdup(clawt_task_get_id(task));
    g_assert_cmpuint(seen.tries, ==, 0);

    daemon_stop(&fixture);
    fixture.start_helpers = TRUE;
    fixture.retry_ms = 10;
    daemon_start(&fixture);

    task = wait_for_finished(&fixture, task_id);
    g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_FAILED);
    g_assert_nonnull(strstr(clawt_task_get_reason(task),
                            "could not be started"));
    g_assert_cmpuint(seen.gave_up, ==, 1);

    daemon_teardown(&fixture);
    g_log_remove_handler(G_LOG_DOMAIN, handler);
    g_log_set_always_fatal(fatal);
}

gint
main(gint argc, gchar *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/ephemeral/tag-syntax", test_tag_syntax);
    g_test_add_func("/ephemeral/well-known-table", test_well_known_table);
    g_test_add_func("/ephemeral/find-by-tag-and-warnings", test_find_by_tag_and_warnings);
    g_test_add_func("/ephemeral/names", test_names);
    g_test_add_func("/ephemeral/spawn-copy-strips-inherited",
                    test_spawn_copy_strips_inherited);
    g_test_add_func("/ephemeral/restored-entry-strips-inherited",
                    test_restored_entry_strips_inherited);
    g_test_add_func("/ephemeral/scratch-copy-never-autostarts",
                    test_scratch_copy_never_autostarts);
    g_test_add_func("/ephemeral/permission-defaults", test_permission_defaults);
    g_test_add_func("/ephemeral/spawn-records-and-lists", test_spawn_records_and_lists);
    g_test_add_func("/ephemeral/spawn-writes-off-the-loop",
                    test_spawn_writes_off_the_loop);
    g_test_add_func("/ephemeral/limits-and-computer", test_limits_and_computer);
    g_test_add_func("/ephemeral/never-more-than-its-parent",
                    test_never_more_than_its_parent);
    g_test_add_func("/ephemeral/no-more-than-its-parent-later",
                    test_no_more_than_its_parent_later);
    g_test_add_func("/ephemeral/shared-machine-is-not-inherited",
                    test_shared_machine_is_not_inherited);
    g_test_add_func("/ephemeral/reap-rules", test_reap_rules);
    g_test_add_func("/ephemeral/persists-and-reparents", test_persists_and_reparents);
    g_test_add_func("/ephemeral/reload-before-the-store-lands",
                    test_reload_before_the_store_lands);
    g_test_add_func("/ephemeral/reminder-once", test_reminder_once);
    g_test_add_func("/ephemeral/start-failure-retried-then-settles",
                    test_a_start_that_fails_is_retried_then_settles);
    g_test_add_func("/ephemeral/restart-starts-a-helper-with-work",
                    test_a_restart_starts_a_helper_with_work);

    return g_test_run();
}
