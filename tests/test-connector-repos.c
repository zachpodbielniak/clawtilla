/*
 * test-connector-repos.c - Repository allowlist on a forge connector
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #222.  The allowlist is decided in this process, from the
 * plan, with no forge lookup.  A path component here must not start
 * with "subprocess": GLib would skip that test and ok would not equal
 * plan.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"

static gchar *allowed_only[] = { "owner/allowed", NULL };
static gchar *none[] = { NULL };

static JsonObject *
parse_object(const gchar *json)
{
    g_autoptr(JsonParser) parser = json_parser_new();

    g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
    return json_object_ref(json_node_get_object(json_parser_get_root(parser)));
}

static void
expect_allow(const gchar *provider,
             gchar      **repos,
             const gchar *tool,
             const gchar *args)
{
    g_autoptr(JsonObject) object = NULL;
    g_autofree gchar *refusal = NULL;

    if (args != NULL)
        object = parse_object(args);

    g_assert_true(clawt_connector_repos_admit(provider, repos, tool,
                                              object, &refusal));
    g_assert_null(refusal);
}

static void
expect_deny(const gchar *provider,
            gchar      **repos,
            const gchar *tool,
            const gchar *args,
            const gchar *needle)
{
    g_autoptr(JsonObject) object = NULL;
    g_autofree gchar *refusal = NULL;
    guint i;

    if (args != NULL)
        object = parse_object(args);

    g_assert_false(clawt_connector_repos_admit(provider, repos, tool,
                                               object, &refusal));
    g_assert_nonnull(refusal);
    g_assert_nonnull(strstr(refusal, needle));

    for (i = 0; repos != NULL && repos[i] != NULL; i++)
        g_assert_nonnull(strstr(refusal, repos[i]));
}

typedef struct {
    gint calls;
} Inner;

static gboolean
inner_gate(const gchar *tool,
           JsonObject  *arguments,
           gchar      **refusal,
           gpointer     user_data)
{
    Inner *inner = user_data;

    (void)tool;
    (void)arguments;
    (void)refusal;
    inner->calls++;
    return TRUE;
}

static ClawtConnectorPlan *
plan_for(const gchar *provider, gchar **repos)
{
    ClawtConnectorPlan *plan = g_new0(ClawtConnectorPlan, 1);

    plan->provider = g_strdup(provider);

    if (repos != NULL && repos[0] != NULL)
        plan->repos = g_strdupv(repos);

    return plan;
}

static void
test_catalogue_names_each_tool_once(void)
{
    g_assert_true(clawt_connector_repos_catalogue_ok());
}

static void
test_allowed_issue_passes_and_reaches_the_inner_gate(void)
{
    g_autoptr(ClawtConnectorPlan) plan = plan_for("github", allowed_only);
    Inner inner = { 0 };
    ClawtMcpRelayPolicy policy;
    g_autofree gchar *to_server = NULL;
    g_autofree gchar *to_client = NULL;
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"create_issue\",\"arguments\":{"
        "\"owner\":\"owner\",\"repo\":\"allowed\",\"title\":\"t\"}}}";

    expect_allow("github", allowed_only, "create_issue",
                 "{\"owner\":\"owner\",\"repo\":\"allowed\"}");

    clawt_connector_relay_policy_from_plan(plan, inner_gate, &inner,
                                           NULL, &policy);
    g_assert_true(policy.gate != inner_gate);

    clawt_mcp_relay_policy_outbound(&policy, line, &to_server, &to_client);

    g_assert_nonnull(to_server);
    g_assert_null(to_client);
    g_assert_cmpint(inner.calls, ==, 1);
}

static void
test_other_repository_is_refused_and_names_the_allowlist(void)
{
    g_autoptr(ClawtConnectorPlan) plan = plan_for("github", allowed_only);
    Inner inner = { 0 };
    ClawtMcpRelayPolicy policy;
    g_autofree gchar *to_server = NULL;
    g_autofree gchar *to_client = NULL;
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"create_issue\",\"arguments\":{"
        "\"owner\":\"owner\",\"repo\":\"other\"}}}";

    expect_deny("github", allowed_only, "create_issue",
                "{\"owner\":\"owner\",\"repo\":\"other\"}",
                "owner/other");

    clawt_connector_relay_policy_from_plan(plan, inner_gate, &inner,
                                           NULL, &policy);
    clawt_mcp_relay_policy_outbound(&policy, line, &to_server, &to_client);

    g_assert_null(to_server);
    g_assert_nonnull(to_client);
    g_assert_nonnull(strstr(to_client, "owner/allowed"));
    g_assert_nonnull(strstr(to_client, "owner/other"));
    g_assert_cmpint(inner.calls, ==, 0);
}

static void
test_a_call_with_no_repository_is_refused(void)
{
    expect_deny("github", allowed_only, "create_issue",
                "{\"title\":\"t\"}",
                "does not name a repository");
    expect_deny("github", allowed_only, "create_issue", NULL,
                "does not name a repository");
    expect_deny("gitlab", allowed_only, "create_issue",
                "{\"title\":\"t\"}",
                "does not name a repository");
}

static void
test_without_repos_the_gate_is_unchanged(void)
{
    g_autoptr(ClawtConnectorPlan) unset = plan_for("github", NULL);
    g_autoptr(ClawtConnectorPlan) empty = plan_for("github", none);
    Inner inner = { 0 };
    ClawtMcpRelayPolicy policy;
    g_autofree gchar *to_server = NULL;
    g_autofree gchar *to_client = NULL;
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"create_issue\",\"arguments\":{"
        "\"owner\":\"owner\",\"repo\":\"other\"}}}";

    expect_allow("github", NULL, "create_issue",
                 "{\"owner\":\"anyone\",\"repo\":\"else\"}");
    expect_allow("github", none, "search_issues", "{\"query\":\"repo:x\"}");
    expect_allow(NULL, NULL, "create_issue", NULL);

    clawt_connector_relay_policy_from_plan(unset, inner_gate, &inner,
                                           NULL, &policy);
    g_assert_true(policy.gate == inner_gate);
    g_assert_true(policy.gate_data == &inner);

    clawt_mcp_relay_policy_outbound(&policy, line, &to_server, &to_client);
    g_assert_nonnull(to_server);
    g_assert_cmpint(inner.calls, ==, 1);

    clawt_connector_relay_policy_from_plan(empty, inner_gate, &inner,
                                           NULL, &policy);
    g_assert_true(policy.gate == inner_gate);
}

static void
test_globs_do_not_cross_a_slash_unless_asked(void)
{
    gchar *one[] = { "owner/*", NULL };
    gchar *group[] = { "group/*", NULL };
    gchar *deep[] = { "group/**", NULL };
    gchar *two[] = { "group/*/*", NULL };
    gchar *star[] = { "*", NULL };
    gchar *both[] = { "*/*", NULL };

    expect_allow("github", one, "create_issue",
                 "{\"owner\":\"owner\",\"repo\":\"allowed\"}");
    expect_allow("github", one, "create_issue",
                 "{\"owner\":\"owner\",\"repo\":\"nope\"}");
    expect_deny("gitlab", one, "create_issue",
                "{\"id\":\"owner/sub/proj\"}",
                "owner/sub/proj");
    expect_deny("gitlab", group, "create_issue",
                "{\"id\":\"group/sub/proj\"}",
                "group/sub/proj");
    expect_allow("gitlab", group, "create_issue",
                 "{\"id\":\"group/proj\"}");
    expect_allow("gitlab", deep, "create_issue",
                 "{\"id\":\"group/proj\"}");
    expect_allow("gitlab", deep, "create_issue",
                 "{\"id\":\"group/sub/proj\"}");
    expect_deny("gitlab", deep, "create_issue",
                "{\"id\":\"group\"}",
                "not a repository name");
    expect_allow("gitlab", two, "create_issue",
                 "{\"id\":\"group/sub/proj\"}");
    expect_deny("gitlab", two, "create_issue",
                "{\"id\":\"group/proj\"}",
                "group/proj");
    expect_deny("github", star, "create_issue",
                "{\"owner\":\"owner\",\"repo\":\"allowed\"}",
                "owner/allowed");
    expect_allow("github", both, "create_issue",
                 "{\"owner\":\"owner\",\"repo\":\"allowed\"}");
    expect_deny("gitlab", both, "create_issue",
                "{\"id\":\"group/sub/proj\"}",
                "group/sub/proj");

    {
        gchar *mid[] = { "a/**/b", NULL };
        gchar *twice[] = { "**/**", NULL };

        expect_allow("gitlab", mid, "create_issue",
                     "{\"id\":\"a/mid/b\"}");
        expect_allow("gitlab", mid, "create_issue",
                     "{\"id\":\"a/x/y/b\"}");
        expect_deny("gitlab", mid, "create_issue",
                    "{\"id\":\"a/b\"}",
                    "a/b");
        expect_deny("github", twice, "create_issue",
                    "{\"owner\":\"owner\",\"repo\":\"allowed\"}",
                    "owner/allowed");
    }
}

static void
test_case_follows_the_forge(void)
{
    gchar *folded[] = { "Owner/Allowed", NULL };
    gchar *gitlab[] = { "group/proj", NULL };

    expect_allow("github", allowed_only, "create_issue",
                 "{\"owner\":\"Owner\",\"repo\":\"Allowed\"}");
    expect_allow("gitea", folded, "issue_write",
                 "{\"owner\":\"owner\",\"repo\":\"allowed\"}");
    expect_allow("forgejo", allowed_only, "create_issue",
                 "{\"owner\":\"OWNER\",\"repo\":\"ALLOWED\"}");
    expect_deny("gitlab", gitlab, "create_issue",
                "{\"id\":\"Group/Proj\"}",
                "Group/Proj");
    expect_allow("gitlab", gitlab, "create_issue",
                 "{\"id\":\"group/proj\"}");
}

static void
test_parent_segment_is_refused(void)
{
    expect_deny("github", allowed_only, "create_issue",
                "{\"owner\":\"allowed\",\"repo\":\"../other\"}",
                "not a repository name");
}

static void
test_encoded_slash_is_refused(void)
{
    expect_deny("github", allowed_only, "create_issue",
                "{\"owner\":\"allowed%2fother\",\"repo\":\"x\"}",
                "not a repository name");
}

static void
test_encoded_dotdot_is_refused(void)
{
    expect_deny("github", allowed_only, "create_issue",
                "{\"owner\":\"owner\",\"repo\":\"%2e%2e\"}",
                "not a repository name");
}

static void
test_double_encoding_is_refused(void)
{
    expect_deny("github", allowed_only, "create_issue",
                "{\"owner\":\"owner\",\"repo\":\"%252e%252e\"}",
                "not a repository name");
}

static void
test_extra_slashes_are_refused(void)
{
    expect_deny("gitlab", allowed_only, "create_issue",
                "{\"id\":\"owner//allowed\"}",
                "not a repository name");
    expect_deny("github", allowed_only, "create_issue",
                "{\"repository\":\"owner//allowed\","
                "\"owner\":\"owner\",\"repo\":\"allowed\"}",
                "not a repository name");
}

static void
test_internal_whitespace_is_refused(void)
{
    expect_deny("github", allowed_only, "create_issue",
                "{\"owner\":\"owner\",\"repo\":\"all owed\"}",
                "not a repository name");
}

static void
test_surrounding_whitespace_still_matches(void)
{
    expect_allow("github", allowed_only, "create_issue",
                 "{\"owner\":\" owner \",\"repo\":\" allowed \"}");
}

static void
test_disagreement_is_refused(void)
{
    gchar *both[] = { "5", "group/proj", NULL };

    expect_deny("github", allowed_only, "create_issue",
                "{\"owner\":\"owner\",\"repo\":\"allowed\","
                "\"repository\":\"owner/other\"}",
                "not the same");
    expect_deny("gitlab", both, "create_issue",
                "{\"id\":\"group/proj\",\"project_id\":5}",
                "not the same");
    expect_deny("gitlab", both, "create_issue",
                "{\"project_id\":\"5\",\"project_path\":\"group/proj\"}",
                "not the same");
}

static void
test_numeric_id_is_not_resolved(void)
{
    gchar *ids[] = { "5", "group/proj", NULL };

    expect_deny("gitlab", allowed_only, "create_issue",
                "{\"id\":\"123\"}",
                "not resolved");
    expect_deny("gitlab", allowed_only, "create_issue",
                "{\"project_id\":123}",
                "not resolved");
    expect_allow("gitlab", ids, "create_issue", "{\"id\":\"5\"}");
    expect_allow("gitlab", ids, "create_issue", "{\"project_id\":5}");
    expect_deny("gitlab", ids, "create_issue",
                "{\"id\":\"0123\"}",
                "not resolved");
    expect_allow("gitlab", ids, "get_issue", "{\"id\":\"5\"}");
    expect_allow("gitlab", ids, "get_issue", "{\"id\":5}");
    expect_deny("github", ids, "create_issue",
                "{\"owner\":\"5\",\"repo\":\"proj\"}",
                "5/proj");
}

static void
test_absolute_url_is_refused(void)
{
    expect_deny("gitlab", allowed_only, "create_issue",
                "{\"url\":\"https://gitlab.com/owner/allowed\"}",
                "not a repository name");
    expect_deny("github", allowed_only, "create_issue",
                "{\"owner\":\"owner\",\"repo\":\"allowed\","
                "\"url\":\"https://github.com/owner/allowed\"}",
                "not a repository name");
}

/*
 * On a tool that names its repository by owner and repo, a number called
 * `id` is a label, a milestone or a release.  The repository still decides,
 * and an `id` that is not a number is judged as one.
 */
static void
test_a_record_id_is_not_a_repository(void)
{
    expect_allow("gitea", allowed_only, "milestone_write",
                 "{\"owner\":\"owner\",\"repo\":\"allowed\",\"id\":7}");
    expect_allow("forgejo", allowed_only, "milestone_write",
                 "{\"owner\":\"owner\",\"repo\":\"allowed\",\"id\":\"7\"}");
    expect_deny("gitea", allowed_only, "milestone_write",
                "{\"owner\":\"owner\",\"repo\":\"other\",\"id\":7}",
                "owner/other");
    expect_deny("gitea", allowed_only, "milestone_write",
                "{\"owner\":\"owner\",\"repo\":\"allowed\","
                "\"id\":\"owner/other\"}", "owner/other");
    expect_deny("gitea", allowed_only, "milestone_write", "{\"id\":7}",
                "does not name a repository");
}

static void
test_related_repository_must_be_listed(void)
{
    expect_allow("gitea", allowed_only, "issue_write",
                 "{\"owner\":\"owner\",\"repo\":\"allowed\","
                 "\"related_owner\":\"owner\",\"related_repo\":\"allowed\"}");
    expect_deny("gitea", allowed_only, "issue_write",
                "{\"owner\":\"owner\",\"repo\":\"allowed\","
                "\"related_owner\":\"owner\",\"related_repo\":\"other\"}",
                "owner/other");
    expect_deny("forgejo", allowed_only, "issue_write",
                "{\"owner\":\"owner\",\"repo\":\"allowed\","
                "\"related_owner\":\"owner\"}",
                "does not name a repository");
}

static void
test_search_and_unknown_are_refused(void)
{
    expect_deny("github", allowed_only, "search_issues",
                "{\"query\":\"repo:owner/allowed\"}",
                "global search");
    expect_deny("gitlab", allowed_only, "search",
                "{\"scope\":\"projects\"}",
                "global search");
    expect_deny("gitea", allowed_only, "search_repos",
                "{\"q\":\"allowed\"}",
                "global search");
    expect_deny("github", allowed_only, "frobnicate",
                "{\"owner\":\"owner\",\"repo\":\"allowed\"}",
                "not listed as safe");
    expect_deny("slack", allowed_only, "post",
                "{}",
                "not listed as safe");
    expect_deny("github", allowed_only, "create_issue",
                "{\"repository\":\"owner/allowed\"}",
                "does not name a repository");
}

static void
test_repo_less_tools_stay_available(void)
{
    expect_allow("github", allowed_only, "get_me", NULL);
    expect_allow("github", allowed_only, "get_me", "{}");
    expect_allow("github", allowed_only, "list_notifications", NULL);
    expect_allow("gitlab", allowed_only, "get_user", NULL);
    expect_allow("gitea", allowed_only, "get_me", NULL);
    expect_allow("forgejo", allowed_only, "notification_read", NULL);
    expect_deny("github", allowed_only, "get_me",
                "{\"owner\":\"owner\",\"repo\":\"other\"}",
                "owner/other");
    expect_deny("gitlab", allowed_only, "list_todos",
                "{\"id\":\"group/other\"}",
                "group/other");
}

static void
test_question_mark_is_not_a_wildcard(void)
{
    gchar *pattern[] = { "own?r/allowed", NULL };

    expect_deny("github", pattern, "create_issue",
                "{\"owner\":\"owner\",\"repo\":\"allowed\"}",
                "owner/allowed");
}

static void
test_a_broken_pattern_matches_nothing(void)
{
    gchar *pattern[] = { "owner/../allowed", NULL };
    gchar *encoded[] = { "group%2Fproj", NULL };

    expect_deny("github", pattern, "create_issue",
                "{\"owner\":\"owner\",\"repo\":\"allowed\"}",
                "owner/allowed");
    expect_allow("gitlab", encoded, "create_issue",
                 "{\"id\":\"group/proj\"}");
}

static void
test_source_and_target_must_each_be_listed(void)
{
    gchar *both[] = { "group/a", "group/b", NULL };

    expect_allow("gitlab", both, "link_work_items",
                 "{\"id\":\"group/a\",\"source_project_id\":\"group/a\","
                 "\"target_project_id\":\"group/b\"}");
    expect_deny("gitlab", both, "link_work_items",
                "{\"id\":\"group/a\",\"source_project_id\":\"group/a\","
                "\"target_project_id\":\"group/c\"}",
                "group/c");
    expect_deny("gitlab", both, "link_work_items",
                "{\"id\":\"group/a\",\"source_project_id\":\"group/a\"}",
                "does not name a repository");
}

static void
test_no_network_on_the_check_path(void)
{
    g_autofree gchar *source = NULL;
    g_autofree gchar *path = NULL;
    const gchar *forbidden[] = {
        "soup_", "g_socket", "g_file_", "g_spawn", "g_subprocess",
        "libsoup", "GTask", "g_thread", NULL
    };
    guint i;

    /*
     * The refusal is the contract: a numeric id is compared to the list
     * and never looked up.  The source of the check is in this tree and
     * has no forge call of its own.
     */
    expect_deny("gitlab", allowed_only, "create_issue",
                "{\"project_id\":\"999\"}",
                "not resolved");

    path = g_build_filename(CLAWT_TEST_SRCDIR,
                            "src", "integration",
                            "clawt-connector-repos.c", NULL);
    g_assert_true(g_file_get_contents(path, &source, NULL, NULL));
    g_assert_nonnull(strstr(source, "clawt_connector_repos_admit"));

    for (i = 0; forbidden[i] != NULL; i++)
        g_assert_null(strstr(source, forbidden[i]));
}

static void
test_plan_copies_the_allowlist(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-repos-XXXXXX", NULL);
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) catalog = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    const ClawtConnectorInfo *info;
    ClawtIntegrationConfig *instance;

    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s/state\"\n"
        "integrations:\n"
        "  - name: acct\n"
        "    type: connector\n"
        "    provider: github\n"
        "    repos: [\"owner/allowed\", \"group/*\"]\n",
        dir);

    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    catalog = clawt_connector_catalog_load(NULL, NULL);
    info = clawt_connector_catalog_find(catalog, "github");
    g_assert_nonnull(info);

    instance = clawt_config_get_integration(config, "acct");
    g_assert_nonnull(instance);
    binding = clawt_integration_binding_for_instance(
        instance, clawt_integration_find("connector"), NULL);
    g_assert_nonnull(binding);

    plan = clawt_connector_plan_new(info, binding, "token", &error);
    g_assert_no_error(error);
    g_assert_nonnull(plan);
    g_assert_cmpstr(plan->provider, ==, "github");
    g_assert_nonnull(plan->repos);
    g_assert_cmpstr(plan->repos[0], ==, "owner/allowed");
    g_assert_cmpstr(plan->repos[1], ==, "group/*");
    g_assert_null(plan->repos[2]);

    clawt_test_remove_tree(dir);
}

static void
test_a_listing_is_not_a_call(void)
{
    g_autoptr(ClawtConnectorPlan) plan = plan_for("github", allowed_only);
    Inner inner = { 0 };
    ClawtMcpRelayPolicy policy;
    g_autofree gchar *to_server = NULL;
    g_autofree gchar *to_client = NULL;
    const gchar *line =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}";

    clawt_connector_relay_policy_from_plan(plan, inner_gate, &inner,
                                           NULL, &policy);
    clawt_mcp_relay_policy_outbound(&policy, line, &to_server, &to_client);

    g_assert_nonnull(to_server);
    g_assert_null(to_client);
    g_assert_cmpint(inner.calls, ==, 0);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/connector/repos/catalogue",
                    test_catalogue_names_each_tool_once);
    g_test_add_func("/connector/repos/allowed",
                    test_allowed_issue_passes_and_reaches_the_inner_gate);
    g_test_add_func("/connector/repos/other",
                    test_other_repository_is_refused_and_names_the_allowlist);
    g_test_add_func("/connector/repos/missing",
                    test_a_call_with_no_repository_is_refused);
    g_test_add_func("/connector/repos/unset",
                    test_without_repos_the_gate_is_unchanged);
    g_test_add_func("/connector/repos/globs",
                    test_globs_do_not_cross_a_slash_unless_asked);
    g_test_add_func("/connector/repos/case",
                    test_case_follows_the_forge);
    g_test_add_func("/connector/repos/dotdot",
                    test_parent_segment_is_refused);
    g_test_add_func("/connector/repos/encoded-slash",
                    test_encoded_slash_is_refused);
    g_test_add_func("/connector/repos/encoded-dotdot",
                    test_encoded_dotdot_is_refused);
    g_test_add_func("/connector/repos/double-encoding",
                    test_double_encoding_is_refused);
    g_test_add_func("/connector/repos/extra-slashes",
                    test_extra_slashes_are_refused);
    g_test_add_func("/connector/repos/whitespace",
                    test_internal_whitespace_is_refused);
    g_test_add_func("/connector/repos/trim",
                    test_surrounding_whitespace_still_matches);
    g_test_add_func("/connector/repos/disagree",
                    test_disagreement_is_refused);
    g_test_add_func("/connector/repos/numeric",
                    test_numeric_id_is_not_resolved);
    g_test_add_func("/connector/repos/url",
                    test_absolute_url_is_refused);
    g_test_add_func("/connector-repos/a-record-id-is-not-a-repository",
                    test_a_record_id_is_not_a_repository);
    g_test_add_func("/connector/repos/related",
                    test_related_repository_must_be_listed);
    g_test_add_func("/connector/repos/search",
                    test_search_and_unknown_are_refused);
    g_test_add_func("/connector/repos/safe",
                    test_repo_less_tools_stay_available);
    g_test_add_func("/connector/repos/question",
                    test_question_mark_is_not_a_wildcard);
    g_test_add_func("/connector/repos/pattern",
                    test_a_broken_pattern_matches_nothing);
    g_test_add_func("/connector/repos/ends",
                    test_source_and_target_must_each_be_listed);
    g_test_add_func("/connector/repos/no-network",
                    test_no_network_on_the_check_path);
    g_test_add_func("/connector/repos/plan",
                    test_plan_copies_the_allowlist);
    g_test_add_func("/connector/repos/listing",
                    test_a_listing_is_not_a_call);

    return g_test_run();
}
