/*
 * test-venture.c - The VENTURE connector, and the confirmations bridge
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every one of these runs against a fixture.  `make test` reaches no
 * network and needs no VENTURE server, which is why the bridge takes
 * its transport as a function rather than dialling for itself: the
 * mapping, the deduplication and the retry are the whole of what can go
 * wrong here, and none of them needs a socket to be wrong in front of.
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

#include "clawt-test-util.h"

/*
 * The daemon half reaches core/clawt-daemon-private.h directly, because
 * that header *is* the interface of src/core/daemon-venture.c.  There is
 * no way in through the IPC surface: the bridge has no verbs of its own
 * -- answering a venture decision is `decision.answer`, which is the
 * point -- so the only thing an outside test could assert on is that a
 * request came back OK, which it would with the wire cut.
 */
#include "core/clawt-daemon-private.h"

/* ── The catalogue entry ─────────────────────────────────────────── */

static const ClawtConnectorInfo *
venture_entry(void)
{
    gsize n = 0;
    const ClawtConnectorInfo *builtin = clawt_connector_catalog_builtin(&n);
    gsize i;

    for (i = 0; i < n; i++) {
        if (g_strcmp0(builtin[i].id, "venture") == 0)
            return &builtin[i];
    }

    return NULL;
}

static void
test_venture_is_in_the_builtin_catalogue(void)
{
    const ClawtConnectorInfo *info = venture_entry();

    g_assert_nonnull(info);

    /*
     * default_instance is what makes every URL field relative, and it
     * is the whole of what says "this is a service you run yourself".
     * Without it the entry would be read as absolute URLs and pointing
     * an agent at a second server would silently reach the first.
     */
    g_assert_cmpstr(info->default_instance, ==, "http://localhost:8747");

    /* The credential goes in an environment variable, never a header
     * here: `venturectl mcp` is a stdio server and reads it. */
    g_assert_cmpint(info->placement, ==, CLAWT_CREDENTIAL_PLACEMENT_ENV);
    g_assert_cmpstr(info->credential_name, ==, "VENTURE_TOKEN");
    g_assert_cmpstr(info->instance_var, ==, "VENTURE_URL");
    g_assert_cmpstr(info->server_command, ==, "venturectl");
    g_assert_nonnull(info->server_args);
    g_assert_cmpstr(info->server_args[0], ==, "mcp");
}

/*
 * The nineteen tools venturectl mcp serves.
 *
 * Written down here as well as in the catalogue on purpose: this is the
 * one place the two projects agree in writing, and a tool renamed
 * upstream should fail here rather than as an agent quietly narrowed to
 * nothing by its own `tools:` list.  The list is VENTURE's
 * docs/mcp.org table, in its order.
 */
static void
test_the_nineteen_tools_are_declared(void)
{
    static const gchar *const expected[] = {
        "venture_schema", "venture_list", "venture_get", "venture_create",
        "venture_update", "venture_delete", "venture_reports",
        "venture_report", "venture_confirmations", "venture_modules",
        "venture_links", "venture_link", "venture_dashboards",
        "venture_dashboard", "venture_dashboard_build", "venture_factory",
        "venture_inbox", "venture_runs", "venture_desk", NULL
    };

    const ClawtConnectorInfo *info = venture_entry();
    gsize i;
    gsize count = 0;

    g_assert_nonnull(info->known_tools);

    for (i = 0; info->known_tools[i] != NULL; i++)
        count++;

    g_assert_cmpuint(count, ==, 19);

    for (i = 0; expected[i] != NULL; i++) {
        gsize j;
        gboolean found = FALSE;

        for (j = 0; info->known_tools[j] != NULL; j++) {
            if (g_strcmp0(expected[i], info->known_tools[j]) == 0) {
                found = TRUE;
                break;
            }
        }

        g_assert_true(found);
    }
}

/*
 * Every URL field joined onto the instance, and none left absolute.
 *
 * A mixture is how a self-hosted connector ends up quietly
 * authenticating against somebody else's server: one field that is
 * absolute goes on pointing at the flagship host however the instance
 * is configured.
 */
static void
test_every_url_field_joins_onto_the_instance(void)
{
    const ClawtConnectorInfo *info = venture_entry();
    const gchar *const fields[] = {
        info->auth_url, info->token_url, info->revoke_url, info->server_url
    };
    g_autofree gchar *base = NULL;
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(fields); i++) {
        g_autofree gchar *resolved = NULL;

        if (fields[i] == NULL)
            continue;

        g_assert_false(g_str_has_prefix(fields[i], "http://"));
        g_assert_false(g_str_has_prefix(fields[i], "https://"));

        resolved = clawt_connector_resolve_url(info, fields[i],
                                               "https://books.example");
        g_assert_true(g_str_has_prefix(resolved, "https://books.example"));
    }

    /* And the empty endpoint, which is how the bridge asks for the
     * instance itself. */
    base = clawt_connector_resolve_url(info, "", "https://books.example");
    g_assert_true(g_str_has_prefix(base, "https://books.example"));
}

/* ── What reaches the tool server ────────────────────────────────── */

typedef struct {
    gchar       *dir;
    ClawtConfig *config;
    GPtrArray   *catalog;
} PlanFixture;

static ClawtIntegrationBinding *
build_venture_binding(PlanFixture *fixture, const gchar *body,
                      const ClawtConnectorInfo **out_info)
{
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;
    ClawtIntegrationConfig *instance;

    fixture->dir = g_dir_make_tmp("clawt-venture-XXXXXX", NULL);

    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s/state\"\n"
        "integrations:\n"
        "  - name: books\n"
        "    type: connector\n"
        "    provider: venture\n"
        "%s",
        fixture->dir, body);

    fixture->config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    fixture->catalog = clawt_connector_catalog_load(NULL, NULL);

    instance = clawt_config_get_integration(fixture->config, "books");
    g_assert_nonnull(instance);

    *out_info = clawt_connector_catalog_find(fixture->catalog, "venture");
    g_assert_nonnull(*out_info);

    return clawt_integration_binding_for_instance(
        instance, clawt_integration_find("connector"), NULL);
}

static void
plan_fixture_teardown(PlanFixture *fixture)
{
    g_clear_pointer(&fixture->catalog, g_ptr_array_unref);
    g_clear_object(&fixture->config);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
}

static gboolean
strv_contains_substring(GStrv strv, const gchar *needle)
{
    gsize i;

    if (strv == NULL)
        return FALSE;

    for (i = 0; strv[i] != NULL; i++) {
        if (strstr(strv[i], needle) != NULL)
            return TRUE;
    }

    return FALSE;
}

/*
 * The assertion this file shares with test-connector.c, and the reason
 * both exist: the token reaches the environment and *nothing else*.  An
 * argv is readable from the process table by everything on the machine.
 */
static void
test_the_token_is_in_the_environment_and_not_the_argv(void)
{
    PlanFixture fixture = { 0 };
    const ClawtConnectorInfo *info = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    g_autoptr(GError) error = NULL;

    binding = build_venture_binding(&fixture, "", &info);
    plan = clawt_connector_plan_new(info, binding, "vt_liveT0ken", &error);

    g_assert_no_error(error);
    g_assert_nonnull(plan);

    g_assert_true(strv_contains_substring(plan->envp,
                                          "VENTURE_TOKEN=vt_liveT0ken"));
    g_assert_false(strv_contains_substring(plan->argv, "vt_liveT0ken"));
    g_assert_null(plan->header_value);

    /* The server, as the catalogue names it. */
    g_assert_nonnull(plan->argv);
    g_assert_cmpstr(plan->argv[1], ==, "mcp");

    plan_fixture_teardown(&fixture);
}

/*
 * apply_writes: the default and `off` keep venturectl staging, `all`
 * adds --apply-writes, a typo is `off`, and an `args:` somebody wrote
 * is left exactly as written.
 */
static void
test_apply_writes_reaches_the_server(void)
{
    static const struct {
        const gchar *body;
        gboolean     applies;
        ClawtApplyWrites level;
    } cases[] = {
        { "", FALSE, CLAWT_APPLY_WRITES_OFF },
        { "    apply_writes: \"off\"\n", FALSE, CLAWT_APPLY_WRITES_OFF },
        { "    apply_writes: all\n", TRUE, CLAWT_APPLY_WRITES_ALL },
        { "    apply_writes: everything\n", FALSE, CLAWT_APPLY_WRITES_OFF },
        { "    apply_writes: all\n    args: [mcp]\n", FALSE,
          CLAWT_APPLY_WRITES_ALL },
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        PlanFixture fixture = { 0 };
        const ClawtConnectorInfo *info = NULL;
        g_autoptr(ClawtIntegrationBinding) binding = NULL;
        g_autoptr(ClawtConnectorPlan) plan = NULL;
        g_autoptr(GError) error = NULL;

        /* an unknown level is read as off, never as all */
        binding = build_venture_binding(&fixture, cases[i].body, &info);

        plan = clawt_connector_plan_new(info, binding, "vt_x", &error);
        g_assert_no_error(error);

        g_assert_cmpint(clawt_connector_apply_writes(binding), ==,
                        cases[i].level);
        g_assert_cmpstr(plan->argv[1], ==, "mcp");
        g_assert_cmpint(strv_contains_substring(plan->argv,
                                                "--apply-writes"), ==,
                        cases[i].applies);

        plan_fixture_teardown(&fixture);
    }
}


/*
 * Two stand-in venturectl binaries in a temporary directory: one whose
 * --help lists `--apply-writes[=low-risk]` (VENTURE 0.10.0 on) and one
 * with only the bare flag (older). @which is "new" or "old".
 */
static gchar *
fake_venturectl(const gchar *dir, const gchar *which)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *script = NULL;
    gchar *path = g_build_filename(dir, which, NULL);

    script = g_strdup_printf(
        "#!/bin/sh\n"
        "echo 'Usage: venturectl [OPTION...] COMMAND'\n"
        "echo '  --apply-writes%s   mcp only: let write tools apply'\n",
        g_strcmp0(which, "new") == 0 ? "[=low-risk]" : "");

    g_assert_true(g_file_set_contents(path, script, -1, &error));
    g_assert_no_error(error);
    g_assert_cmpint(g_chmod(path, 0755), ==, 0);

    return path;
}

/*
 * apply_writes: low_risk passes `--apply-writes=low-risk` to a
 * venturectl that understands it, and against an older one falls back to
 * staging everything -- never to the bare `--apply-writes`, which would
 * let every write through.
 */
static void
test_apply_writes_low_risk(void)
{
    g_autofree gchar *bins = g_dir_make_tmp("clawt-venturectl-XXXXXX", NULL);
    g_autofree gchar *fresh = fake_venturectl(bins, "new");
    g_autofree gchar *stale = fake_venturectl(bins, "old");
    const gchar *commands[] = { fresh, stale };
    gsize i;

    g_assert_true(clawt_connector_venturectl_has_low_risk(fresh));
    g_assert_false(clawt_connector_venturectl_has_low_risk(stale));
    /* asked twice, answered the same from the cache */
    g_assert_true(clawt_connector_venturectl_has_low_risk(fresh));

    for (i = 0; i < G_N_ELEMENTS(commands); i++) {
        PlanFixture fixture = { 0 };
        const ClawtConnectorInfo *info = NULL;
        g_autoptr(ClawtIntegrationBinding) binding = NULL;
        g_autoptr(ClawtConnectorPlan) plan = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *body = g_strdup_printf(
            "    command: \"%s\"\n    apply_writes: low_risk\n", commands[i]);
        gboolean is_new = (i == 0);

        binding = build_venture_binding(&fixture, body, &info);

        if (!is_new)
            g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                                  "*cannot classify writes*");

        plan = clawt_connector_plan_new(info, binding, "vt_x", &error);
        g_assert_no_error(error);
        g_test_assert_expected_messages();

        g_assert_cmpint(clawt_connector_apply_writes(binding), ==,
                        CLAWT_APPLY_WRITES_LOW_RISK);
        g_assert_cmpint(clawt_connector_venture_apply_writes(binding), ==,
                        is_new ? CLAWT_APPLY_WRITES_LOW_RISK
                               : CLAWT_APPLY_WRITES_OFF);
        g_assert_cmpstr(plan->argv[0], ==, commands[i]);
        g_assert_cmpstr(plan->argv[1], ==, "mcp");
        g_assert_cmpint(g_strv_contains((const gchar *const *)plan->argv,
                                        "--apply-writes=low-risk"), ==,
                        is_new);
        g_assert_false(g_strv_contains((const gchar *const *)plan->argv,
                                       "--apply-writes"));

        plan_fixture_teardown(&fixture);
    }

    clawt_test_remove_tree(bins);
}

/*
 * And the instance, which a stdio server has no other way to learn.
 *
 * Without it `venturectl mcp` falls back to its own default of
 * localhost:8747 -- so a connector pointed at a second server would
 * start a tool server that quietly talks to the first, which is exactly
 * the failure `default_instance` exists to prevent.
 */
static void
test_the_instance_reaches_the_server_environment(void)
{
    PlanFixture fixture = { 0 };
    const ClawtConnectorInfo *info = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    g_autoptr(GError) error = NULL;

    binding = build_venture_binding(&fixture,
                                    "    instance: https://books.example\n",
                                    &info);
    plan = clawt_connector_plan_new(info, binding, "vt_x", &error);

    g_assert_no_error(error);
    g_assert_true(strv_contains_substring(
        plan->envp, "VENTURE_URL=https://books.example"));

    /* No trailing slash: the servers want an origin, not a URL. */
    g_assert_false(strv_contains_substring(plan->envp,
                                           "VENTURE_URL=https://books.example/"));

    plan_fixture_teardown(&fixture);
}

/* ── Two agents, one token ───────────────────────────────────────── */

static gchar *
warning_mentioning(GPtrArray *warnings, const gchar *needle)
{
    guint i;

    for (i = 0; warnings != NULL && i < warnings->len; i++) {
        const gchar *text = g_ptr_array_index(warnings, i);

        if (strstr(text, needle) != NULL)
            return g_strdup(text);
    }

    return NULL;
}

/*
 * venture audits by actor.  Two agents holding one token are one actor
 * in that trail, so which of them filed a change stops being
 * answerable -- and so does whether a person, a rule or the AI did.
 *
 * The `connector` integration type declares no identity keys, because
 * a fleet-wide GitHub account is what "give all of them GitHub" means.
 * This is the entry saying otherwise for itself, and the message has to
 * say *why*, or it reads as pedantry.
 */
static void
test_two_agents_on_one_venture_token_are_warned_about(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-venture-id-XXXXXX", NULL);
    g_autofree gchar *yaml = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) warnings = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *found = NULL;

    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "  tailscale: false\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "connectors:\n"
        "  dir: \"%s/connectors.d\"\n"
        "integrations:\n"
        "  - name: books\n"
        "    type: connector\n"
        "    provider: venture\n"
        "    scope: all\n"
        "    token_file: \"%s/secrets/connector-books.json\"\n"
        "agents:\n"
        "  - id: bookkeeper\n"
        "  - id: analyst\n",
        dir, dir, dir, dir, dir, dir);

    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    g_assert_false(clawt_integration_validate_fleet(config, &warnings));

    found = warning_mentioning(warnings, "token_file");
    g_assert_nonnull(found);

    /* Both agents named, so the file can be fixed without guessing. */
    g_assert_nonnull(strstr(found, "bookkeeper"));
    g_assert_nonnull(strstr(found, "analyst"));

    /* And what it costs, which is the half a bare instruction lacks. */
    g_assert_nonnull(strstr(found, "audits by actor"));

    clawt_test_remove_tree(dir);
}

/*
 * The control: a connector that does *not* declare identity keys must
 * go on being shareable, because sharing one is what a fleet-wide
 * account is for.  Without this the test above would pass against a
 * change that warned about every connector.
 */
static void
test_a_shared_github_connector_is_not_warned_about(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-venture-gh-XXXXXX", NULL);
    g_autofree gchar *yaml = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) warnings = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *found = NULL;

    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "  tailscale: false\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "connectors:\n"
        "  dir: \"%s/connectors.d\"\n"
        "integrations:\n"
        "  - name: code\n"
        "    type: connector\n"
        "    provider: github\n"
        "    scope: all\n"
        "    token_file: \"%s/secrets/connector-code.json\"\n"
        "agents:\n"
        "  - id: one\n"
        "  - id: two\n",
        dir, dir, dir, dir, dir, dir);

    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    clawt_integration_validate_fleet(config, &warnings);

    found = warning_mentioning(warnings, "token_file");
    g_assert_null(found);

    clawt_test_remove_tree(dir);
}

/* ── Reading the queue ───────────────────────────────────────────── */

static gchar *
fixture_body(const gchar *name)
{
    g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES, name, NULL);
    gchar *body = NULL;

    g_assert_true(g_file_get_contents(path, &body, NULL, NULL));

    return body;
}

static void
test_a_confirmation_parses_into_a_card(void)
{
    g_autofree gchar *body = fixture_body("venture-confirmations.json");
    g_autoptr(GPtrArray) cards = NULL;
    g_autoptr(GError) error = NULL;
    ClawtVentureConfirmation *first;
    ClawtVentureConfirmation *second;

    cards = clawt_venture_confirmations_parse(body, -1, &error);

    g_assert_no_error(error);
    g_assert_cmpuint(cards->len, ==, 2);

    first = g_ptr_array_index(cards, 0);
    g_assert_cmpstr(first->id, ==, "a3f9c118");
    g_assert_cmpstr(first->summary, ==, "Create expense \"Cover art\"");
    g_assert_cmpstr(first->record_type, ==, "expense");
    g_assert_cmpstr(first->origin_name, ==, "books-agent");

    /*
     * A creation carries no record id, and venture omits the member
     * rather than sending 0 -- a client that read 0 as an id would go
     * looking for a row that does not exist.
     */
    g_assert_cmpint(first->record_id, ==, 0);

    /* The diff is rendered so somebody can answer from the card alone. */
    g_assert_nonnull(first->diff);
    g_assert_nonnull(strstr(first->diff, "Cover art"));
    g_assert_nonnull(strstr(first->diff, "25000"));

    second = g_ptr_array_index(cards, 1);
    g_assert_cmpint(second->record_id, ==, 42);
}

/*
 * A body that is not a list is not an empty queue.
 *
 * A proxy's error page, a login redirect and the wrong port all parse
 * as *something*, and reading any of them as "nothing is waiting" would
 * report a healthy inbox about a server nobody reached.
 */
static void
test_a_body_that_is_not_a_list_is_an_error(void)
{
    g_autoptr(GPtrArray) cards = NULL;
    g_autoptr(GError) error = NULL;

    cards = clawt_venture_confirmations_parse("{\"error\":\"unauthorized\"}",
                                              -1, &error);

    g_assert_null(cards);
    g_assert_nonnull(error);
}

/* ── The bridge ──────────────────────────────────────────────────── */

typedef struct {
    gchar              *dir;
    ClawtDecisionStore *decisions;
    ClawtVentureBridge *bridge;
    GPtrArray          *sent;      /* gchar*, "METHOD url" */
    gboolean            fail;      /* answer every request with an error */
    const gchar        *health;    /* what /api/v1/health says, or NULL */
} BridgeFixture;

/*
 * What `whoami` says for the fixture's one token, in the shape VENTURE
 * answers it -- and the actor venture-confirmations.json's cards carry
 * as their origin, so they are this source's own.
 */
#define BOOKS_WHOAMI \
    "{\"actor\": \"books-agent\", \"role\": \"editor\", " \
    "\"user\": {\"id\": 7, \"username\": \"bookkeeper\"}}"

/*
 * The transport, as a test provides it.
 *
 * It records what it was asked for and answers however the fixture
 * says, which is what lets "an answer given while the server is
 * unreachable" be a case rather than an outage somebody has to arrange.
 */
static void
record_request(ClawtVentureBridge *bridge, guint request_id,
               const gchar *method, const gchar *url, const gchar *token,
               gpointer user_data)
{
    BridgeFixture *fixture = user_data;

    g_ptr_array_add(fixture->sent, g_strdup_printf("%s %s", method, url));

    /* The token must be handed over, or nothing would authenticate. */
    g_assert_nonnull(token);

    if (fixture->fail) {
        g_autoptr(GError) error = NULL;

        g_set_error_literal(&error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "Connection refused");
        clawt_venture_bridge_complete(bridge, request_id, NULL, 0, error);
        return;
    }

    /*
     * An empty queue, spelled as venture spells it.  Answering a GET
     * with an empty *string* would be a parse failure, which is a
     * different case and has its own test.
     */
    if (g_strcmp0(method, "GET") == 0 &&
        g_str_has_suffix(url, "/api/v1/health")) {
        clawt_venture_bridge_complete(
            bridge, request_id,
            fixture->health != NULL ? fixture->health
                                    : "{\"staged_writes\": true}",
            -1, NULL);
        return;
    }

    if (g_strcmp0(method, "GET") == 0 &&
        g_str_has_suffix(url, "/api/v1/whoami")) {
        clawt_venture_bridge_complete(bridge, request_id, BOOKS_WHOAMI, -1,
                                      NULL);
        return;
    }

    if (g_strcmp0(method, "GET") == 0) {
        clawt_venture_bridge_complete(bridge, request_id, "[]", -1, NULL);
        return;
    }

    clawt_venture_bridge_complete(bridge, request_id, "", 0, NULL);
}

static void
bridge_fixture_setup(BridgeFixture *fixture)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-venture-br-XXXXXX", NULL);
    path = g_build_filename(fixture->dir, "decisions.db", NULL);

    fixture->decisions = clawt_decision_store_new(path, &error);
    g_assert_no_error(error);

    fixture->sent = g_ptr_array_new_with_free_func(g_free);
    fixture->bridge = clawt_venture_bridge_new(fixture->decisions, NULL);

    clawt_venture_bridge_set_request_func(fixture->bridge, record_request,
                                          fixture, NULL);
    clawt_venture_bridge_set_source(fixture->bridge, "books",
                                    "https://books.example", "vt_secret",
                                    "bookkeeper");
}

/*
 * One poll, so the source has said who it is.
 *
 * The bridge files nothing on an instance until every source there has
 * answered whoami -- a card routed before its owner is known would land
 * with the wrong agent -- so a test that ingests a queue first lets the
 * fixture's one source introduce itself, then forgets what that sent.
 */
static void
bridge_fixture_learn(BridgeFixture *fixture)
{
    clawt_venture_bridge_poll(fixture->bridge);
    g_assert_cmpstr(clawt_venture_bridge_get_actor(fixture->bridge, "books"),
                    ==, "books-agent");
    g_ptr_array_set_size(fixture->sent, 0);
}

static void
bridge_fixture_teardown(BridgeFixture *fixture)
{
    g_clear_object(&fixture->bridge);
    g_clear_object(&fixture->decisions);
    g_clear_pointer(&fixture->sent, g_ptr_array_unref);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
}

static void
test_a_confirmation_becomes_a_decision(void)
{
    BridgeFixture fixture = { 0 };
    g_autofree gchar *body = fixture_body("venture-confirmations.json");
    g_autoptr(GPtrArray) open = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtDecision) raised = NULL;
    g_autofree gchar *id = NULL;

    bridge_fixture_setup(&fixture);
    bridge_fixture_learn(&fixture);

    g_assert_cmpuint(clawt_venture_bridge_ingest(fixture.bridge, "books",
                                                 body, -1, &error), ==, 2);
    g_assert_no_error(error);

    open = clawt_decision_store_list(fixture.decisions, TRUE);
    g_assert_cmpuint(open->len, ==, 2);

    id = clawt_venture_decision_id("books", "a3f9c118");
    raised = clawt_decision_store_get(fixture.decisions, id);
    g_assert_nonnull(raised);

    /* Filed against the agent the connector is bound to. */
    g_assert_cmpstr(clawt_decision_get_agent(raised), ==, "bookkeeper");

    /*
     * The default is reject, and honestly so: nothing is written until
     * somebody approves, and venture drops a card nobody answers.
     */
    g_assert_cmpstr(clawt_decision_get_default(raised), ==, "reject");

    /*
     * And reversible_until stays unset.  venture's own soft delete is
     * the undo; a deadline invented here would be a promise clawtilla
     * cannot keep, and clawt_decision_is_urgent() reads it as pressure.
     */
    g_assert_cmpint(clawt_decision_get_reversible_until(raised), ==, 0);

    /* The question carries what the change is, so it can be answered
     * without opening venture's own web interface. */
    g_assert_nonnull(strstr(clawt_decision_get_question(raised),
                            "Cover art"));

    /* And never the credential. */
    g_assert_null(strstr(clawt_decision_get_question(raised), "vt_secret"));

    bridge_fixture_teardown(&fixture);
}

/*
 * The same card, polled again.
 *
 * venture keeps a pending confirmation in its queue until somebody
 * answers it or its TTL runs out, so a one-minute poll sees the same
 * card sixty times an hour.  Raising it each time would fill the inbox
 * with one copy per interval of every change nobody has got to yet.
 */
static void
test_polling_twice_raises_one_decision(void)
{
    BridgeFixture fixture = { 0 };
    g_autofree gchar *body = fixture_body("venture-confirmations.json");
    g_autoptr(GPtrArray) open = NULL;

    bridge_fixture_setup(&fixture);
    bridge_fixture_learn(&fixture);

    g_assert_cmpuint(clawt_venture_bridge_ingest(fixture.bridge, "books",
                                                 body, -1, NULL), ==, 2);
    g_assert_cmpuint(clawt_venture_bridge_ingest(fixture.bridge, "books",
                                                 body, -1, NULL), ==, 0);

    open = clawt_decision_store_list(fixture.decisions, TRUE);
    g_assert_cmpuint(open->len, ==, 2);

    bridge_fixture_teardown(&fixture);
}

/*
 * One unreadable card must not hide every other change waiting on
 * somebody.  The next poll would fail identically, so a hard error here
 * would mean an inbox that quietly stopped updating.
 */
static void
test_a_malformed_card_is_skipped_and_the_rest_kept(void)
{
    BridgeFixture fixture = { 0 };
    g_autofree gchar *body =
        fixture_body("venture-confirmations-malformed.json");
    g_autoptr(GError) error = NULL;
    guint raised;

    bridge_fixture_setup(&fixture);
    bridge_fixture_learn(&fixture);

    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*could not be read and was skipped*");

    raised = clawt_venture_bridge_ingest(fixture.bridge, "books", body, -1,
                                         &error);

    g_test_assert_expected_messages();

    g_assert_no_error(error);
    g_assert_cmpuint(raised, ==, 1);

    bridge_fixture_teardown(&fixture);
}

/* ── Answering ───────────────────────────────────────────────────── */

static void
test_approve_and_reject_post_the_right_endpoint(void)
{
    BridgeFixture fixture = { 0 };
    g_autofree gchar *body = fixture_body("venture-confirmations.json");
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;

    bridge_fixture_setup(&fixture);
    bridge_fixture_learn(&fixture);
    clawt_venture_bridge_ingest(fixture.bridge, "books", body, -1, NULL);

    first = clawt_venture_decision_id("books", "a3f9c118");
    second = clawt_venture_decision_id("books", "77bd0e42");

    g_assert_true(clawt_venture_bridge_answer(fixture.bridge, first,
                                              "approve"));
    g_assert_true(clawt_venture_bridge_answer(fixture.bridge, second,
                                              "reject"));

    g_assert_cmpuint(fixture.sent->len, ==, 2);
    g_assert_cmpstr(g_ptr_array_index(fixture.sent, 0), ==,
                    "POST https://books.example"
                    "/api/v1/confirmations/a3f9c118/approve");
    g_assert_cmpstr(g_ptr_array_index(fixture.sent, 1), ==,
                    "POST https://books.example"
                    "/api/v1/confirmations/77bd0e42/reject");

    /* Delivered, so nothing is still owed. */
    g_assert_cmpuint(clawt_venture_bridge_pending_answers(fixture.bridge),
                     ==, 0);

    bridge_fixture_teardown(&fixture);
}

/*
 * A decision nobody here raised is not ours to answer.
 *
 * `decision.answer` offers every answer to the bridge, so this is the
 * gate that keeps an agent's own `clawtilla_ask` from being posted at
 * somebody's books.
 */
static void
test_a_decision_from_elsewhere_is_not_ours(void)
{
    BridgeFixture fixture = { 0 };

    bridge_fixture_setup(&fixture);

    g_assert_false(clawt_venture_bridge_answer(fixture.bridge,
                                               "dec-1234", "approve"));
    g_assert_cmpuint(fixture.sent->len, ==, 0);

    bridge_fixture_teardown(&fixture);
}

/*
 * An answer given while venture is unreachable is owed, not lost.
 *
 * The operator answered once and has no reason to look again; a POST
 * that vanished would leave the change waiting in venture until its TTL
 * dropped it, and nobody would ever know the answer had not landed.
 */
static void
test_an_answer_that_cannot_be_delivered_is_retried(void)
{
    BridgeFixture fixture = { 0 };
    g_autofree gchar *body = fixture_body("venture-confirmations.json");
    g_autofree gchar *id = NULL;

    bridge_fixture_setup(&fixture);
    bridge_fixture_learn(&fixture);
    clawt_venture_bridge_ingest(fixture.bridge, "books", body, -1, NULL);

    id = clawt_venture_decision_id("books", "a3f9c118");
    fixture.fail = TRUE;

    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*it stays queued*");
    g_assert_true(clawt_venture_bridge_answer(fixture.bridge, id, "approve"));
    g_test_assert_expected_messages();

    g_assert_cmpuint(clawt_venture_bridge_pending_answers(fixture.bridge),
                     ==, 1);
    g_assert_cmpstr(clawt_venture_bridge_pending_answer_url(fixture.bridge, 0),
                    ==,
                    "https://books.example"
                    "/api/v1/confirmations/a3f9c118/approve");

    /* And the next poll sends it again, this time to a server that
     * answers. */
    fixture.fail = FALSE;
    g_ptr_array_set_size(fixture.sent, 0);

    clawt_venture_bridge_poll(fixture.bridge);

    g_assert_cmpuint(clawt_venture_bridge_pending_answers(fixture.bridge),
                     ==, 0);
    g_assert_cmpstr(g_ptr_array_index(fixture.sent, 0), ==,
                    "POST https://books.example"
                    "/api/v1/confirmations/a3f9c118/approve");

    bridge_fixture_teardown(&fixture);
}

/*
 * And it survives the daemon going away.
 *
 * The retry queue is in memory, so a restart loses it -- but venture is
 * still holding the card, and a card still pending against a decision
 * that was answered is proof the answer never landed.  Re-queueing from
 * that is what makes the durable half durable; an in-memory list alone
 * would have quietly dropped the answer.
 */
static void
test_an_answer_lost_to_a_restart_is_re_queued_from_the_store(void)
{
    BridgeFixture fixture = { 0 };
    g_autofree gchar *body = fixture_body("venture-confirmations.json");
    g_autofree gchar *id = NULL;
    g_autoptr(ClawtDecision) settled = NULL;
    g_autoptr(GError) error = NULL;

    bridge_fixture_setup(&fixture);
    bridge_fixture_learn(&fixture);
    clawt_venture_bridge_ingest(fixture.bridge, "books", body, -1, NULL);

    id = clawt_venture_decision_id("books", "a3f9c118");

    /* Answered in the store, and nothing queued -- which is the state a
     * daemon comes back up in. */
    settled = clawt_decision_store_answer(fixture.decisions, id, "approve",
                                          &error);
    g_assert_no_error(error);
    g_assert_cmpuint(clawt_venture_bridge_pending_answers(fixture.bridge),
                     ==, 0);

    /* venture still lists it, so the answer never arrived. */
    clawt_venture_bridge_ingest(fixture.bridge, "books", body, -1, NULL);

    g_assert_cmpuint(clawt_venture_bridge_pending_answers(fixture.bridge),
                     ==, 0);
    g_assert_cmpuint(fixture.sent->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(fixture.sent, 0), ==,
                    "POST https://books.example"
                    "/api/v1/confirmations/a3f9c118/approve");

    bridge_fixture_teardown(&fixture);
}

/*
 * A free-text answer that is not recognisably an approval is a
 * rejection.  That is the safe direction: a misread "yes" writes to
 * somebody's books and a misread "no" leaves a card to answer again.
 */
static void
test_an_unrecognised_answer_rejects(void)
{
    g_assert_true(clawt_venture_answer_is_approval("approve"));
    g_assert_true(clawt_venture_answer_is_approval("Approved"));
    g_assert_true(clawt_venture_answer_is_approval("yes"));

    g_assert_false(clawt_venture_answer_is_approval("reject"));
    g_assert_false(clawt_venture_answer_is_approval("no"));
    g_assert_false(clawt_venture_answer_is_approval(NULL));

    /*
     * And the one a substring match gets wrong.  "do not approve" holds
     * the word and means the opposite of it.
     */
    g_assert_false(clawt_venture_answer_is_approval("do not approve this"));
}

/*
 * A confirmation id arrives from another program and lands in a path
 * segment.  One carrying a slash would reach a different route
 * entirely, and the one thing a POST here must not do is arrive
 * somewhere nobody named.
 */
static void
test_a_confirmation_id_cannot_escape_its_path_segment(void)
{
    g_autofree gchar *url =
        clawt_venture_answer_url("https://books.example",
                                 "../../../admin", TRUE);

    g_assert_nonnull(url);
    g_assert_null(strstr(url, "/admin"));
    g_assert_true(g_str_has_prefix(url,
                                   "https://books.example"
                                   "/api/v1/confirmations/"));
}

/* ── The capability URL ──────────────────────────────────────────── */

/*
 * podomation's webhook module takes a URL and nothing else -- no
 * Authorization, no signature header -- so the venture recipe cannot
 * authenticate any other way.  The generic provider exists for callers
 * that are not a forge, and this is the shape of caller it was written
 * for.
 */
static void
test_a_url_secret_opens_a_generic_trigger(void)
{
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_trigger_provider_accepts_url_secret(
        CLAWT_TRIGGER_PROVIDER_GENERIC));

    g_assert_true(clawt_trigger_verify_url_secret(
        CLAWT_TRIGGER_PROVIDER_GENERIC, "s3cret", "s3cret", &error));
    g_assert_no_error(error);

    /* Wrong by one byte. */
    g_assert_false(clawt_trigger_verify_url_secret(
        CLAWT_TRIGGER_PROVIDER_GENERIC, "s3cret", "s3crev", NULL));

    /* Absent entirely. */
    g_assert_false(clawt_trigger_verify_url_secret(
        CLAWT_TRIGGER_PROVIDER_GENERIC, "s3cret", NULL, NULL));
    g_assert_false(clawt_trigger_verify_url_secret(
        CLAWT_TRIGGER_PROVIDER_GENERIC, "s3cret", "", NULL));

    /* And a trigger with no secret is never opened by one. */
    g_assert_false(clawt_trigger_verify_url_secret(
        CLAWT_TRIGGER_PROVIDER_GENERIC, NULL, "s3cret", NULL));
}

/*
 * And it can never open a forge.
 *
 * Every forge can sign, and letting one be opened by a string in a
 * query would mean the weakest scheme any caller could reach for was
 * the scheme every trigger accepted -- which is what "sniffing may
 * never widen a configured trigger" already forbids one layer up.
 */
static void
test_a_url_secret_never_opens_a_forge(void)
{
    static const ClawtTriggerProvider forges[] = {
        CLAWT_TRIGGER_PROVIDER_FORGEJO,
        CLAWT_TRIGGER_PROVIDER_GITEA,
        CLAWT_TRIGGER_PROVIDER_GITHUB,
        CLAWT_TRIGGER_PROVIDER_GITLAB,
        CLAWT_TRIGGER_PROVIDER_VENTURE
    };

    gsize i;

    for (i = 0; i < G_N_ELEMENTS(forges); i++) {
        g_assert_false(clawt_trigger_provider_accepts_url_secret(forges[i]));

        g_assert_false(clawt_trigger_verify_url_secret(forges[i], "s3cret",
                                                       "s3cret", NULL));
    }
}

/* ── The wire ────────────────────────────────────────────────────── */

/*
 * Everything above is the bridge in isolation, and this codebase's most
 * expensive recurring bug is a mechanism that works in isolation and
 * reaches nobody.  So: does a venture connector in the config actually
 * become a source, and does an operator's answer actually reach it?
 */

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    ClawtDaemon  *daemon;
    GMainContext *context;
    GPtrArray    *sent;
    const gchar  *extra_yaml;   /* appended to the config, or NULL */
    const gchar  *integration_extra;  /* more keys on the connector */
    const gchar  *instance;           /* its server, or NULL for one that
                                       * nothing here reaches */
} DaemonFixture;

static void
daemon_record_request(ClawtVentureBridge *bridge, guint request_id,
                      const gchar *method, const gchar *url,
                      const gchar *token, gpointer user_data)
{
    DaemonFixture *fixture = user_data;

    (void)token;

    g_ptr_array_add(fixture->sent, g_strdup_printf("%s %s", method, url));

    if (g_str_has_suffix(url, "/api/v1/health")) {
        clawt_venture_bridge_complete(bridge, request_id,
                                      "{\"staged_writes\": true}", -1,
                                      NULL);
        return;
    }

    if (g_str_has_suffix(url, "/api/v1/whoami")) {
        clawt_venture_bridge_complete(bridge, request_id, BOOKS_WHOAMI, -1,
                                      NULL);
        return;
    }

    clawt_venture_bridge_complete(bridge, request_id, "[]", -1, NULL);
}

static void
daemon_fixture_setup(DaemonFixture *fixture)
{
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *secrets = NULL;
    g_autofree gchar *token_path = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-venture-d-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);
    fixture->sent = g_ptr_array_new_with_free_func(g_free);

    /* The credential lives in a 0600 file, never in the config. */
    secrets = g_build_filename(fixture->dir, "secrets", NULL);
    g_assert_cmpint(g_mkdir_with_parents(secrets, 0700), ==, 0);

    token_path = g_build_filename(secrets, "connector-books.json", NULL);
    g_assert_true(g_file_set_contents(
        token_path, "{\"access_token\": \"vt_live\"}", -1, &error));
    g_assert_no_error(error);

    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "secrets:\n  dir: \"%s\"\n"
        "connectors:\n  dir: \"%s/connectors.d\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "integrations:\n"
        "  - name: books\n"
        "    type: connector\n"
        "    provider: venture\n"
        "    scope: all\n"
        "    instance: \"%s\"\n"
        "    token_file: \"%s\"\n"
        "%s"
        "agents:\n  - id: bookkeeper\n"
        "%s",
        fixture->dir, fixture->dir, fixture->dir, secrets, fixture->dir,
        fixture->dir,
        fixture->instance != NULL ? fixture->instance
                                  : "https://books.example",
        token_path,
        fixture->integration_extra != NULL ? fixture->integration_extra : "",
        fixture->extra_yaml != NULL ? fixture->extra_yaml : "");

    g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1,
                                      &error));
    g_assert_no_error(error);

    fixture->context = g_main_context_new();
    fixture->daemon = clawt_daemon_new(fixture->config_path,
                                       fixture->context);

    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);

    /*
     * The daemon's own transport is replaced before anything can use it.
     * Its first poll is a whole interval away, so nothing has left the
     * machine -- and after this nothing can.
     */
    g_assert_nonnull(fixture->daemon->venture);
    clawt_venture_bridge_set_request_func(fixture->daemon->venture,
                                          daemon_record_request, fixture,
                                          NULL);
}

static void
daemon_fixture_teardown(DaemonFixture *fixture)
{
    if (fixture->daemon != NULL) {
        clawt_daemon_stop(fixture->daemon);
        clawt_test_daemon_stopped();
        g_clear_object(&fixture->daemon);
    }

    if (fixture->context != NULL) {
        while (g_main_context_iteration(fixture->context, FALSE))
            ;
    }

    g_clear_pointer(&fixture->context, g_main_context_unref);
    g_clear_pointer(&fixture->sent, g_ptr_array_unref);

    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
    g_free(fixture->config_path);
}

/*
 * A configured connector becomes a source, with the instance it names.
 *
 * The failure this catches is the whole-feature one: a bridge built,
 * a timer armed and nothing bound, which from outside is exactly a
 * VENTURE server whose queue is always empty.
 */
static void
test_a_configured_connector_becomes_a_source(void)
{
    DaemonFixture fixture = { 0 };

    daemon_fixture_setup(&fixture);

    g_assert_cmpuint(
        clawt_venture_bridge_source_count(fixture.daemon->venture), ==, 1);
    g_assert_true(clawt_venture_bridge_has_source(fixture.daemon->venture,
                                                  "books"));

    /*
     * And it polls the instance the config named, not the default --
     * asking first, once, whether that server stages writes at all and
     * who the connector's token is there.
     */
    clawt_venture_bridge_poll(fixture.daemon->venture);

    g_assert_cmpuint(fixture.sent->len, ==, 3);
    g_assert_cmpstr(g_ptr_array_index(fixture.sent, 0), ==,
                    "GET https://books.example/api/v1/health");
    g_assert_cmpstr(g_ptr_array_index(fixture.sent, 1), ==,
                    "GET https://books.example/api/v1/whoami");
    g_assert_cmpstr(g_ptr_array_index(fixture.sent, 2), ==,
                    "GET https://books.example/api/v1/confirmations");
    g_assert_cmpint(clawt_venture_bridge_get_staging(fixture.daemon->venture,
                                                     "books"),
                    ==, CLAWT_VENTURE_STAGING_SUPPORTED);
    g_assert_cmpstr(clawt_venture_bridge_get_actor(fixture.daemon->venture,
                                                   "books"),
                    ==, "books-agent");

    /* Once: the second poll reads the queue and nothing else. */
    clawt_venture_bridge_poll(fixture.daemon->venture);
    g_assert_cmpuint(fixture.sent->len, ==, 4);
    g_assert_cmpstr(g_ptr_array_index(fixture.sent, 3), ==,
                    "GET https://books.example/api/v1/confirmations");

    daemon_fixture_teardown(&fixture);
}

/*
 * One connector entry with a token per agent (`per_agent`) is two
 * identities on one server, so it is two sources -- or the bridge, which
 * files each card with the source whose token staged it, would have no
 * source for the second agent's cards and raise none of them.  Both
 * share the server's one queue read.
 */
static void
test_per_agent_tokens_are_a_source_each(void)
{
    DaemonFixture fixture = { 0 };
    g_autofree gchar *sales_token = NULL;
    g_autofree gchar *extra = NULL;
    g_autoptr(GError) error = NULL;
    guint polls = 0;
    guint i;

    /* The isolated HOME is named, not made. */
    g_assert_cmpint(g_mkdir_with_parents(g_get_home_dir(), 0700), ==, 0);
    sales_token = g_build_filename(g_get_home_dir(),
                                   "connector-books-sales.json", NULL);
    g_assert_true(g_file_set_contents(sales_token,
                                      "{\"access_token\": \"vt_sales\"}", -1,
                                      &error));
    g_assert_no_error(error);
    g_assert_cmpint(g_chmod(sales_token, 0600), ==, 0);

    extra = g_strdup_printf("    per_agent:\n"
                            "      sales:\n"
                            "        token_file: \"%s\"\n", sales_token);
    fixture.integration_extra = extra;
    fixture.extra_yaml = "  - id: sales\n";
    daemon_fixture_setup(&fixture);

    g_assert_cmpuint(
        clawt_venture_bridge_source_count(fixture.daemon->venture), ==, 2);
    g_assert_true(clawt_venture_bridge_has_source(fixture.daemon->venture,
                                                  "books"));
    g_assert_true(clawt_venture_bridge_has_source(fixture.daemon->venture,
                                                  "books/sales"));

    clawt_venture_bridge_poll(fixture.daemon->venture);

    for (i = 0; i < fixture.sent->len; i++) {
        if (g_strcmp0(g_ptr_array_index(fixture.sent, i),
                      "GET https://books.example/api/v1/confirmations") == 0)
            polls++;
    }

    g_assert_cmpuint(polls, ==, 1);

    daemon_fixture_teardown(&fixture);
}

/*
 * mirror_tasks on a connector gives its agent a mirroring account and
 * turns the outbox on; without it, no account and no outbox -- a fleet
 * that never asked for the mirror keeps no queue of changes.
 */
static void
test_mirror_tasks_gives_the_agent_an_account(void)
{
    DaemonFixture plain = { 0 };
    DaemonFixture mirrored = { 0 };
    ClawtVentureRef ref = { 0 };
    g_autoptr(JsonNode) described = NULL;

    daemon_fixture_setup(&plain);
    g_assert_nonnull(plain.daemon->venture_mirror);
    g_assert_cmpuint(clawt_venture_mirror_account_count(
        plain.daemon->venture_mirror), ==, 0);
    g_assert_false(clawt_task_store_get_mirror(plain.daemon->task_store));
    daemon_fixture_teardown(&plain);

    mirrored.integration_extra = "    mirror_tasks: true\n";
    daemon_fixture_setup(&mirrored);
    g_assert_true(clawt_venture_mirror_has_account(
        mirrored.daemon->venture_mirror, "bookkeeper"));
    g_assert_true(clawt_task_store_get_mirror(mirrored.daemon->task_store));

    /* and task.show's `venture` reads the store */
    ref.task_id = (gchar *)"task-x";
    ref.instance = (gchar *)"books";
    ref.ticket_id = 12;
    ref.state = (gchar *)"synced";
    ref.url = (gchar *)"https://books.example/tickets/12";
    g_assert_true(clawt_task_store_put_venture_ref(
        mirrored.daemon->task_store, &ref, NULL));
    described = clawt_daemon_venture_mirror_describe(mirrored.daemon,
                                                     "task-x");
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(described), "url"), ==,
        "https://books.example/tickets/12");

    daemon_fixture_teardown(&mirrored);
}

/*
 * A project's VENTURE milestone and goal, as the mirror last read them,
 * are in its agents' PROJECTS.org -- and in a task's project brief.
 */
static void
test_venture_context_reaches_projects_org(void)
{
    DaemonFixture fixture = { 0 };
    g_autofree gchar *path = NULL;
    g_autofree gchar *text = NULL;

    fixture.integration_extra = "    mirror_tasks: true\n";
    fixture.extra_yaml = "projects:\n"
                         "  - id: site\n"
                         "    agents: [bookkeeper]\n"
                         "    venture_milestone_id: 5\n"
                         "    venture_goal_id: 6\n";
    daemon_fixture_setup(&fixture);

    clawt_task_store_put_venture_cursor(fixture.daemon->task_store,
        "context|milestone:5",
        "{\"name\":\"Beta\",\"due_on\":\"2026-12-01\",\"status\":\"open\"}");
    clawt_task_store_put_venture_cursor(fixture.daemon->task_store,
        "context|goal:6",
        "{\"name\":\"Ship\",\"current_value\":4,\"target_value\":12}");
    clawt_daemon_refresh_projects_regions(fixture.daemon);
    /* Queued for the render worker (VENTURE #358): waited for. */
    clawt_daemon_render_flush(fixture.daemon);

    path = g_build_filename(fixture.dir, "agents", "bookkeeper",
                            "PROJECTS.org", NULL);
    g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "- In VENTURE :: milestone *Beta*, due "
                                  "2026-12-01 (open); goal *Ship*: 4 of 12"));

    daemon_fixture_teardown(&fixture);
}

/*
 * And `decision.answer` reaches it.
 *
 * Answering a staged change is not a verb of its own -- it is the same
 * inbox every other decision is answered from, which is the entire
 * point of the bridge. So the wire runs through daemon-misc.c, and a
 * missing call there would leave an operator's approval delivered to
 * the agent and never to VENTURE: the change would sit in its queue
 * until the TTL dropped it, and nobody would look again.
 */
static void
test_answering_a_decision_reaches_venture(void)
{
    DaemonFixture fixture = { 0 };
    g_autofree gchar *body = fixture_body("venture-confirmations.json");
    g_autofree gchar *id = NULL;
    g_autoptr(JsonNode) frame = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonNode) payload = NULL;
    g_autoptr(JsonBuilder) builder = NULL;

    daemon_fixture_setup(&fixture);

    /* Who the connector is, first: nothing is routed until it says. */
    clawt_venture_bridge_poll(fixture.daemon->venture);
    g_ptr_array_set_size(fixture.sent, 0);

    g_assert_cmpuint(clawt_venture_bridge_ingest(fixture.daemon->venture,
                                                 "books", body, -1, NULL),
                     ==, 2);

    id = clawt_venture_decision_id("books", "a3f9c118");

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "decision");
    json_builder_add_string_value(builder, id);
    json_builder_set_member_name(builder, "answer");
    json_builder_add_string_value(builder, "approve");
    json_builder_end_object(builder);
    payload = json_builder_get_root(builder);

    frame = clawt_ipc_request_new("decision.answer", "v1");
    clawt_ipc_frame_set_payload(frame, json_node_ref(payload));

    reply = clawt_daemon_handle_request(fixture.daemon, frame);
    g_assert_false(clawt_ipc_frame_is_error(reply));

    g_assert_cmpuint(fixture.sent->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(fixture.sent, 0), ==,
                    "POST https://books.example"
                    "/api/v1/confirmations/a3f9c118/approve");

    daemon_fixture_teardown(&fixture);
}

/* ── VENTURE's own webhooks ──────────────────────────────────────── */

static GHashTable *
signed_headers(const gchar *secret, const gchar *body, const gchar *event,
               const gchar *delivery)
{
    GHashTable *headers = clawt_trigger_headers_new();
    g_autofree gchar *hex = g_compute_hmac_for_data(
        G_CHECKSUM_SHA256, (const guchar *)secret, strlen(secret),
        (const guchar *)body, strlen(body));
    g_autofree gchar *signature = g_strconcat("sha256=", hex, NULL);

    /* Mixed case on purpose: header names arrive however a server sends them. */
    clawt_trigger_headers_add(headers, "X-Venture-Signature", signature);
    clawt_trigger_headers_add(headers, "X-Venture-Event", event);
    clawt_trigger_headers_add(headers, "X-Venture-Delivery", delivery);

    return headers;
}

static const gchar ENVELOPE[] =
    "{\"event\":\"ticket.updated\",\"delivery\":\"0f0a9f5e\","
    "\"occurred_at\":\"2026-09-12T09:14:02Z\",\"actor\":\"zach\","
    "\"webhook\":{\"id\":1,\"name\":\"clawtilla\"},"
    "\"record\":{\"type\":\"ticket\",\"id\":7,"
    "\"label\":\"Checkout returns 500 on Apple Pay\","
    "\"url\":\"/e/ticket/7\"},\"data\":null}";

static const gchar BUSINESS_EVENT[] =
    "{\"id\":\"6a1e0c52-9b1f-4d7c-8a51-2f0e9b3c1d44\",\"cursor\":41,"
    "\"organization_id\":1,\"event\":\"invoice.paid\","
    "\"occurred_at\":\"2026-11-01T10:00:00Z\",\"source_type\":\"invoice\","
    "\"source_id\":312,\"source_version\":4}";

/*
 * Signed the way VENTURE signs, and nothing else gets in.
 *
 * Each refusal is a different mistake somebody can make: a webhook with
 * no secret sends no signature; GitHub's bare-hex habit is not VENTURE's
 * scheme; a body changed in transit -- or re-serialised by a proxy --
 * is not the body that was signed.
 */
static void
test_a_venture_delivery_must_be_signed(void)
{
    ClawtTriggerHandler *handler =
        clawt_trigger_handler_for(CLAWT_TRIGGER_PROVIDER_VENTURE);
    g_autoptr(GHashTable) good = signed_headers("s3cret", ENVELOPE,
                                                "ticket.updated", "d-1");
    g_autoptr(GHashTable) unsigned_ = clawt_trigger_headers_new();
    g_autoptr(GHashTable) bare = clawt_trigger_headers_new();
    g_autofree gchar *hex = g_compute_hmac_for_data(
        G_CHECKSUM_SHA256, (const guchar *)"s3cret", 6,
        (const guchar *)ENVELOPE, strlen(ENVELOPE));
    const gchar *tampered = "{\"event\":\"ticket.deleted\"}";

    g_assert_true(clawt_trigger_handler_verify(
        handler, "s3cret", good, (const guchar *)ENVELOPE, strlen(ENVELOPE),
        NULL));

    /* The wrong secret. */
    g_assert_false(clawt_trigger_handler_verify(
        handler, "other", good, (const guchar *)ENVELOPE, strlen(ENVELOPE),
        NULL));

    /* No signature at all: an unsigned VENTURE webhook. */
    clawt_trigger_headers_add(unsigned_, "X-Venture-Event", "ticket.updated");
    g_assert_false(clawt_trigger_handler_verify(
        handler, "s3cret", unsigned_, (const guchar *)ENVELOPE,
        strlen(ENVELOPE), NULL));

    /* The right digest without its `sha256=`. */
    clawt_trigger_headers_add(bare, "X-Venture-Signature", hex);
    g_assert_false(clawt_trigger_handler_verify(
        handler, "s3cret", bare, (const guchar *)ENVELOPE, strlen(ENVELOPE),
        NULL));

    /* A different body under the original signature. */
    g_assert_false(clawt_trigger_handler_verify(
        handler, "s3cret", good, (const guchar *)tampered, strlen(tampered),
        NULL));

    /* And an empty configured secret is a refusal, not a waiver. */
    g_assert_false(clawt_trigger_handler_verify(
        handler, "", good, (const guchar *)ENVELOPE, strlen(ENVELOPE),
        NULL));
}

/*
 * The ordinary envelope fills the placeholders a template can name.
 *
 * The values asserted, not just their presence: a record id read as a
 * string from a member VENTURE sends as an integer would be NULL, and a
 * template saying "ticket " with no number reads to an agent as fact.
 */
static void
test_the_venture_envelope_fills_the_placeholders(void)
{
    ClawtTriggerHandler *handler =
        clawt_trigger_handler_for(CLAWT_TRIGGER_PROVIDER_VENTURE);
    g_autoptr(GHashTable) headers = signed_headers("s3cret", ENVELOPE,
                                                   "ticket.updated", "d-1");
    g_autoptr(ClawtTriggerEvent) event = clawt_trigger_handler_normalise(
        handler, headers, (const guchar *)ENVELOPE, strlen(ENVELOPE));
    g_autofree gchar *expanded = NULL;

    g_assert_nonnull(event);
    g_assert_cmpint(clawt_trigger_event_get_provider(event), ==,
                    CLAWT_TRIGGER_PROVIDER_VENTURE);
    g_assert_cmpstr(clawt_trigger_event_get_name(event), ==,
                    "ticket.updated");
    g_assert_cmpstr(clawt_trigger_event_get_delivery_id(event), ==, "d-1");
    g_assert_cmpstr(clawt_trigger_event_get_actor(event), ==, "zach");
    g_assert_cmpstr(clawt_trigger_event_get_kind(event), ==, "ticket");
    g_assert_cmpstr(clawt_trigger_event_get_number(event), ==, "7");
    g_assert_cmpstr(clawt_trigger_event_get_title(event), ==,
                    "Checkout returns 500 on Apple Pay");
    g_assert_cmpstr(clawt_trigger_event_get_url(event), ==, "/e/ticket/7");

    expanded = clawt_trigger_expand_template(
        "{{actor}} changed {{kind}} {{number}}: {{title}}", event);
    g_assert_cmpstr(expanded, ==,
                    "zach changed ticket 7: Checkout returns 500 on Apple Pay");
}

/*
 * A business event is deduplicated on its stable id, not the header.
 *
 * On the durable lane `X-Venture-Delivery` names the delivery
 * obligation, and the same event read back from the replay feed has no
 * header at all.  Keyed on the header, a delivery that arrived both ways
 * would run an agent twice for one paid invoice.
 */
static void
test_a_business_event_is_keyed_on_its_stable_id(void)
{
    ClawtTriggerHandler *handler =
        clawt_trigger_handler_for(CLAWT_TRIGGER_PROVIDER_VENTURE);
    g_autoptr(GHashTable) pushed = signed_headers(
        "s3cret", BUSINESS_EVENT, "invoice.paid", "obligation-9");
    g_autoptr(GHashTable) replayed = clawt_trigger_headers_new();
    g_autoptr(ClawtTriggerEvent) a = clawt_trigger_handler_normalise(
        handler, pushed, (const guchar *)BUSINESS_EVENT,
        strlen(BUSINESS_EVENT));
    g_autoptr(ClawtTriggerEvent) b = clawt_trigger_handler_normalise(
        handler, replayed, (const guchar *)BUSINESS_EVENT,
        strlen(BUSINESS_EVENT));

    g_assert_cmpstr(clawt_trigger_event_get_delivery_id(a), ==,
                    "6a1e0c52-9b1f-4d7c-8a51-2f0e9b3c1d44");
    g_assert_cmpstr(clawt_trigger_event_get_delivery_id(a), ==,
                    clawt_trigger_event_get_delivery_id(b));

    /* The name comes from the body when there is no header to read. */
    g_assert_cmpstr(clawt_trigger_event_get_name(b), ==, "invoice.paid");
    g_assert_cmpstr(clawt_trigger_event_get_kind(b), ==, "invoice");
    g_assert_cmpstr(clawt_trigger_event_get_number(b), ==, "312");

    /* Deliberately nothing else: the lane carries no labels or amounts. */
    g_assert_null(clawt_trigger_event_get_title(b));
}

static void
test_a_venture_delivery_is_sniffed_as_venture(void)
{
    g_autoptr(GHashTable) headers = signed_headers("s", ENVELOPE,
                                                   "ticket.created", "d");
    ClawtTriggerProvider provider = CLAWT_TRIGGER_PROVIDER_GENERIC;

    g_assert_true(clawt_trigger_sniff_provider(headers, &provider));
    g_assert_cmpint(provider, ==, CLAWT_TRIGGER_PROVIDER_VENTURE);
}

/*
 * The provider list every client walks has VENTURE in it.  A client
 * offering a hand-kept list would be the one place it was missing.
 */
static void
test_venture_is_a_provider_the_clients_can_offer(void)
{
    guint i;
    gboolean found = FALSE;

    for (i = 0; i < clawt_trigger_provider_count(); i++) {
        if (g_strcmp0(clawt_trigger_provider_nth_nick(i), "venture") == 0) {
            found = TRUE;
            g_assert_cmpstr(clawt_trigger_provider_nth_label(i), ==,
                            "VENTURE");
        }
    }

    g_assert_true(found);
}

/* ── Whether the server stages ───────────────────────────────────── */

/*
 * Three answers, because "it said no" and "it did not say" lead to
 * different sentences: absent is no, since `staged_writes` arrived with
 * staging itself; a member that is not a boolean is unknown.
 */
static void
test_the_health_answer_has_three_readings(void)
{
    g_autoptr(GError) error = NULL;

    g_assert_cmpint(clawt_venture_health_parse("{\"staged_writes\":true}",
                                               -1, NULL),
                    ==, CLAWT_VENTURE_STAGING_SUPPORTED);
    g_assert_cmpint(clawt_venture_health_parse("{\"staged_writes\":false}",
                                               -1, NULL),
                    ==, CLAWT_VENTURE_STAGING_ABSENT);
    g_assert_cmpint(clawt_venture_health_parse("{\"status\":\"ok\"}", -1,
                                               NULL),
                    ==, CLAWT_VENTURE_STAGING_ABSENT);

    g_assert_cmpint(clawt_venture_health_parse("{\"staged_writes\":\"yes\"}",
                                               -1, &error),
                    ==, CLAWT_VENTURE_STAGING_UNKNOWN);
    g_assert_nonnull(error);
    g_clear_error(&error);

    g_assert_cmpint(clawt_venture_health_parse("[]", -1, &error), ==,
                    CLAWT_VENTURE_STAGING_UNKNOWN);
    g_assert_nonnull(error);
}

/*
 * A server that would apply what it is asked to stage is said out loud,
 * once -- and a probe that failed is asked again rather than remembered
 * as "does not stage".
 */
static void
test_a_server_that_does_not_stage_is_reported(void)
{
    BridgeFixture fixture = { 0 };
    guint i;
    guint probes = 0;

    bridge_fixture_setup(&fixture);

    /* Unreachable first: nothing is concluded from silence. */
    fixture.fail = TRUE;
    clawt_venture_bridge_poll(fixture.bridge);
    g_assert_cmpint(clawt_venture_bridge_get_staging(fixture.bridge, "books"),
                    ==, CLAWT_VENTURE_STAGING_UNKNOWN);

    fixture.fail = FALSE;
    fixture.health = "{\"staged_writes\": false}";

    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*does not stage writes*");
    clawt_venture_bridge_poll(fixture.bridge);
    g_test_assert_expected_messages();

    g_assert_cmpint(clawt_venture_bridge_get_staging(fixture.bridge, "books"),
                    ==, CLAWT_VENTURE_STAGING_ABSENT);

    /* Asked again after the failure, and then not again. */
    clawt_venture_bridge_poll(fixture.bridge);

    for (i = 0; i < fixture.sent->len; i++) {
        if (g_str_has_suffix(g_ptr_array_index(fixture.sent, i),
                             "/api/v1/health"))
            probes++;
    }

    g_assert_cmpuint(probes, ==, 2);

    bridge_fixture_teardown(&fixture);
}

/* ── The business-event feed ─────────────────────────────────────── */

static void
test_the_feed_url_escapes_its_cursor(void)
{
    g_autofree gchar *first = clawt_venture_business_events_url(
        "https://books.example/", 3, NULL, 100);
    g_autofree gchar *later = clawt_venture_business_events_url(
        "https://books.example", 0, "41&limit=1000000", 5000);

    g_assert_cmpstr(first, ==,
                    "https://books.example/api/v1/business-events"
                    "?organization_id=3&after=0&limit=100");

    /* A cursor cannot add a parameter, and the limit is VENTURE's. */
    g_assert_cmpstr(later, ==,
                    "https://books.example/api/v1/business-events"
                    "?after=41%26limit%3D1000000&limit=1000");
}

static void
test_a_feed_page_parses(void)
{
    g_autofree gchar *next = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) events = NULL;
    g_autofree gchar *page = g_strdup_printf(
        "{\"events\":[%s,7,{\"id\":\"b\",\"cursor\":42,"
        "\"source_type\":\"deal\",\"source_id\":3,\"event\":\"deal.won\"}],"
        "\"next_cursor\":42}", BUSINESS_EVENT);

    events = clawt_venture_business_events_parse(page, -1, &next, &error);

    g_assert_no_error(error);
    g_assert_nonnull(events);

    /* The stray `7` is skipped rather than stalling the feed behind it. */
    g_assert_cmpuint(events->len, ==, 2);
    g_assert_cmpstr(next, ==, "42");

    g_free(g_steal_pointer(&next));
    g_clear_pointer(&events, g_ptr_array_unref);

    /* No cursor is an error: saving nothing would replay for ever. */
    events = clawt_venture_business_events_parse("{\"events\":[]}", -1,
                                                 &next, &error);
    g_assert_null(events);
    g_assert_nonnull(error);
}

/*
 * The catch-up, through the daemon's own delivery path.
 *
 * The first read only finds the end; a page read twice runs nothing
 * twice; and the cursor is where the page said.
 */
static void
test_the_feed_is_replayed_once(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) receipts = NULL;
    g_autofree gchar *cursor = NULL;
    g_autofree gchar *saved = NULL;
    g_autofree gchar *page = g_strdup_printf(
        "{\"events\":[%s,{\"id\":\"second\",\"cursor\":42,"
        "\"source_type\":\"deal\",\"source_id\":3,\"event\":\"deal.won\"}],"
        "\"next_cursor\":42}", BUSINESS_EVENT);

    fixture.extra_yaml =
        "triggers:\n"
        "  - id: ledger\n"
        "    agent: bookkeeper\n"
        "    provider: venture\n"
        "    instructions: \"look at {{kind}} {{number}}\"\n"
        "    replay_connector: books\n"
        "    organization_id: 1\n";

    daemon_fixture_setup(&fixture);
    g_assert_nonnull(fixture.daemon->trigger_store);

    /* The baseline: the end is found and nothing is delivered. */
    cursor = clawt_daemon_venture_replay_page(fixture.daemon, "ledger", page,
                                              -1, TRUE, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(cursor, ==, "42");

    receipts = clawt_trigger_store_list_deliveries(
        fixture.daemon->trigger_store, "ledger", 50);
    g_assert_cmpuint(receipts->len, ==, 0);
    g_clear_pointer(&receipts, g_ptr_array_unref);

    /* A real page is delivered -- here captured, by the handshake. */
    g_free(g_steal_pointer(&cursor));
    cursor = clawt_daemon_venture_replay_page(fixture.daemon, "ledger", page,
                                              -1, FALSE, NULL, &error);
    g_assert_no_error(error);

    receipts = clawt_trigger_store_list_deliveries(
        fixture.daemon->trigger_store, "ledger", 50);
    g_assert_cmpuint(receipts->len, ==, 2);
    g_clear_pointer(&receipts, g_ptr_array_unref);

    /* And the same page again changes nothing. */
    g_free(g_steal_pointer(&cursor));
    cursor = clawt_daemon_venture_replay_page(fixture.daemon, "ledger", page,
                                              -1, FALSE, NULL, &error);
    g_assert_no_error(error);

    receipts = clawt_trigger_store_list_deliveries(
        fixture.daemon->trigger_store, "ledger", 50);
    g_assert_cmpuint(receipts->len, ==, 2);

    saved = clawt_trigger_store_get_cursor(fixture.daemon->trigger_store,
                                           "ledger");
    g_assert_cmpstr(saved, ==, "42");

    daemon_fixture_teardown(&fixture);
}

typedef struct {
    gint64  events;     /* how many the feed holds, their cursors 1..n */
    guint   requests;
    guint   fail_from;  /* this request and every later one answers 503 */
} Feed;

/* VENTURE's feed: the events after `after`, oldest first, up to `limit`. */
static void
feed_handler(SoupServer *server, SoupServerMessage *message,
             const char *path, GHashTable *query, gpointer user_data)
{
    Feed *feed = user_data;
    g_autoptr(GString) body = g_string_new("{\"events\":[");
    gint64 after = g_ascii_strtoll(g_hash_table_lookup(query, "after"), NULL,
                                   10);
    gint64 limit = g_ascii_strtoll(g_hash_table_lookup(query, "limit"), NULL,
                                   10);
    gint64 id;

    (void)server;
    g_assert_cmpstr(path, ==, "/api/v1/business-events");
    feed->requests++;

    if (feed->fail_from > 0 && feed->requests >= feed->fail_from) {
        soup_server_message_set_status(message, 503, NULL);
        return;
    }

    for (id = after + 1; id <= feed->events && id <= after + limit; id++)
        g_string_append_printf(body,
            "%s{\"id\":\"e%" G_GINT64_FORMAT "\",\"cursor\":%"
            G_GINT64_FORMAT ",\"source_type\":\"deal\",\"source_id\":3,"
            "\"event\":\"deal.won\"}", id > after + 1 ? "," : "", id, id);

    g_string_append_printf(body, "],\"next_cursor\":%" G_GINT64_FORMAT "}",
                           id - 1);
    soup_server_message_set_status(message, 200, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_COPY, body->str, body->len);
}

/* One tick, and every page it leads to. */
static void
replay_once(DaemonFixture *fixture, Feed *feed, guint until)
{
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
    gint64 settle;

    clawt_daemon_venture_replay_tick(fixture->daemon);

    while (feed->requests < until && g_get_monotonic_time() < deadline)
        g_main_context_iteration(fixture->context, FALSE);
    g_assert_cmpuint(feed->requests, >=, until);

    /* the last answer has yet to be read, and must lead to no more */
    settle = g_get_monotonic_time() + 200 * G_TIME_SPAN_MILLISECOND;
    while (g_get_monotonic_time() < settle)
        g_main_context_iteration(fixture->context, FALSE);
    g_assert_cmpuint(feed->requests, ==, until);
}

static guint
deliveries_to(DaemonFixture *fixture, const gchar *trigger)
{
    g_autoptr(GPtrArray) receipts = clawt_trigger_store_list_deliveries(
        fixture->daemon->trigger_store, trigger, 50);

    return receipts->len;
}

/*
 * A feed longer than one page: the first read follows it to its end and
 * delivers none of it.  Only the first page counted as that read, so
 * everything after event 1000 was run as if it had just happened.
 */
static void
test_a_long_history_is_not_replayed(void)
{
    DaemonFixture fixture = { 0 };
    Feed feed = { 2500, 0, 2 };
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(SoupServer) server = NULL;
    g_autoptr(SoupSession) session = NULL;
    g_autoptr(ClawtTriggerEvent) handshake = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *sock = NULL;
    g_autofree gchar *unsaved = NULL;
    g_autofree gchar *end = NULL;
    g_autofree gchar *later = NULL;

    fixture.instance = "http://127.0.0.1";
    fixture.extra_yaml =
        "triggers:\n"
        "  - id: ledger\n"
        "    agent: bookkeeper\n"
        "    provider: venture\n"
        "    instructions: \"look at {{kind}} {{number}}\"\n"
        "    replay_connector: books\n"
        "    organization_id: 1\n";

    daemon_fixture_setup(&fixture);

    /*
     * A daemon with no cgroup to make task scopes in says so once, when a
     * worker has looked.  Let it, before a warning is expected below:
     * until that one comes every other message is fatal (VENTURE #1133).
     */
    while (clawt_task_scopes_get_probing(fixture.daemon->task_scopes))
        g_main_context_iteration(fixture.context, TRUE);

    g_main_context_push_thread_default(fixture.context);

    sock = g_build_filename(fixture.dir, "feed.sock", NULL);
    address = g_unix_socket_address_new(sock);
    server = soup_server_new(NULL, NULL);
    soup_server_add_handler(server, NULL, feed_handler, &feed, NULL);
    g_assert_true(soup_server_listen(server, address, 0, &error));
    g_assert_no_error(error);
    session = soup_session_new_with_options("remote-connectable", address,
                                            NULL);
    clawt_daemon_venture_replay_set_session(fixture.daemon, session);

    /* Past its handshake, or it is not caught up at all. */
    handshake = clawt_trigger_event_new(CLAWT_TRIGGER_PROVIDER_VENTURE, "x",
                                        NULL);
    clawt_trigger_store_capture(fixture.daemon->trigger_store, "ledger",
                                handshake, NULL);

    /* The second page fails: nothing is saved, so nothing is news yet. */
    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*'ledger' could not catch up*503*");
    replay_once(&fixture, &feed, 2);
    g_test_assert_expected_messages();
    unsaved = clawt_trigger_store_get_cursor(fixture.daemon->trigger_store,
                                             "ledger");
    g_assert_null(unsaved);
    g_assert_cmpuint(deliveries_to(&fixture, "ledger"), ==, 0);

    /* Read again from the start: three pages, and the end. */
    feed.fail_from = 0;
    feed.requests = 0;
    replay_once(&fixture, &feed, 3);
    end = clawt_trigger_store_get_cursor(fixture.daemon->trigger_store,
                                         "ledger");
    g_assert_cmpstr(end, ==, "2500");
    g_assert_cmpuint(deliveries_to(&fixture, "ledger"), ==, 0);

    /* What comes after it is delivered. */
    feed.events = 2501;
    feed.requests = 0;
    replay_once(&fixture, &feed, 1);
    later = clawt_trigger_store_get_cursor(fixture.daemon->trigger_store,
                                           "ledger");
    g_assert_cmpstr(later, ==, "2501");
    g_assert_cmpuint(deliveries_to(&fixture, "ledger"), ==, 1);

    soup_server_disconnect(server);
    g_main_context_pop_thread_default(fixture.context);
    daemon_fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

    g_test_add_func("/venture/in-the-catalogue",
                    test_venture_is_in_the_builtin_catalogue);
    g_test_add_func("/venture/nineteen-tools-declared",
                    test_the_nineteen_tools_are_declared);
    g_test_add_func("/venture/url-fields-join-onto-the-instance",
                    test_every_url_field_joins_onto_the_instance);

    g_test_add_func("/venture/token-not-in-argv",
                    test_the_token_is_in_the_environment_and_not_the_argv);
    g_test_add_func("/venture/plan/apply-writes",
                    test_apply_writes_reaches_the_server);
    g_test_add_func("/venture/mirror-tasks-gives-the-agent-an-account",
                    test_mirror_tasks_gives_the_agent_an_account);
    g_test_add_func("/venture/context-reaches-projects-org",
                    test_venture_context_reaches_projects_org);
    g_test_add_func("/venture/apply-writes-low-risk",
                    test_apply_writes_low_risk);
    g_test_add_func("/venture/instance-reaches-the-server",
                    test_the_instance_reaches_the_server_environment);

    g_test_add_func("/venture/two-agents-one-token-warned",
                    test_two_agents_on_one_venture_token_are_warned_about);
    g_test_add_func("/venture/shared-github-not-warned",
                    test_a_shared_github_connector_is_not_warned_about);

    g_test_add_func("/venture/confirmation-parses",
                    test_a_confirmation_parses_into_a_card);
    g_test_add_func("/venture/not-a-list-is-an-error",
                    test_a_body_that_is_not_a_list_is_an_error);

    g_test_add_func("/venture/confirmation-becomes-a-decision",
                    test_a_confirmation_becomes_a_decision);
    g_test_add_func("/venture/polling-twice-raises-one",
                    test_polling_twice_raises_one_decision);
    g_test_add_func("/venture/malformed-card-skipped",
                    test_a_malformed_card_is_skipped_and_the_rest_kept);

    g_test_add_func("/venture/approve-and-reject-endpoints",
                    test_approve_and_reject_post_the_right_endpoint);
    g_test_add_func("/venture/foreign-decision-not-ours",
                    test_a_decision_from_elsewhere_is_not_ours);
    g_test_add_func("/venture/undeliverable-answer-retried",
                    test_an_answer_that_cannot_be_delivered_is_retried);
    g_test_add_func("/venture/answer-re-queued-from-the-store",
                    test_an_answer_lost_to_a_restart_is_re_queued_from_the_store);
    g_test_add_func("/venture/unrecognised-answer-rejects",
                    test_an_unrecognised_answer_rejects);
    g_test_add_func("/venture/confirmation-id-cannot-escape",
                    test_a_confirmation_id_cannot_escape_its_path_segment);

    g_test_add_func("/venture/url-secret-opens-generic",
                    test_a_url_secret_opens_a_generic_trigger);
    g_test_add_func("/venture/url-secret-never-opens-a-forge",
                    test_a_url_secret_never_opens_a_forge);

    g_test_add_func("/venture/configured-connector-becomes-a-source",
                    test_a_configured_connector_becomes_a_source);
    g_test_add_func("/venture/per-agent-tokens-a-source-each",
                    test_per_agent_tokens_are_a_source_each);
    g_test_add_func("/venture/answering-reaches-venture",
                    test_answering_a_decision_reaches_venture);

    g_test_add_func("/venture/webhook/must-be-signed",
                    test_a_venture_delivery_must_be_signed);
    g_test_add_func("/venture/webhook/envelope-fills-placeholders",
                    test_the_venture_envelope_fills_the_placeholders);
    g_test_add_func("/venture/webhook/business-event-keyed-on-id",
                    test_a_business_event_is_keyed_on_its_stable_id);
    g_test_add_func("/venture/webhook/sniffed",
                    test_a_venture_delivery_is_sniffed_as_venture);
    g_test_add_func("/venture/webhook/offered-to-clients",
                    test_venture_is_a_provider_the_clients_can_offer);

    g_test_add_func("/venture/health/three-readings",
                    test_the_health_answer_has_three_readings);
    g_test_add_func("/venture/health/not-staging-reported",
                    test_a_server_that_does_not_stage_is_reported);

    g_test_add_func("/venture/feed/url-escapes-cursor",
                    test_the_feed_url_escapes_its_cursor);
    g_test_add_func("/venture/feed/page-parses",
                    test_a_feed_page_parses);
    g_test_add_func("/venture/feed/replayed-once",
                    test_the_feed_is_replayed_once);
    g_test_add_func("/venture/feed-long-history-is-not-replayed",
                    test_a_long_history_is_not_replayed);

    return g_test_run();
}
