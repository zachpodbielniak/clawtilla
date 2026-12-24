/*
 * clawt-connector-repos.c - Per-grant repository allowlist
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A forge token is not a repository grant.  `tools: [create_issue]`
 * still lets the worker file wherever that token can reach, because
 * action rules match a tool name and never the call's arguments, and
 * Forgejo and Gitea tokens cannot be scoped to a repository at all.
 *
 * `repos:` is the allowlist.  Matching is pure memory against the list
 * the plan already holds: this file does not open a file, a socket or
 * a forge.  A numeric project id matches only an entry that is that
 * exact id.  Nothing here resolves an id to a path.
 *
 * Glob semantics, the safe choice:
 *
 *   - A single star matches inside one path segment.  It does not cross
 *     a slash, so group-star is group/proj and not group/sub/proj.
 *   - A segment of two stars matches one or more segments, so
 *     group-star-star is group/proj and group/sub/proj, and not group.
 *     Two stars do not match a numeric id.  A pattern may contain that
 *     segment once.  Two of them match nothing, so the comparison stays
 *     a short walk rather than a search that grows with the pattern.
 *   - `?` is a literal character, not a single-character wildcard.
 *   - GitHub, Gitea and Forgejo compare case-insensitively, because
 *     those forges do.  GitLab compares case-sensitively, because a
 *     folded path would be a different project.
 *
 * With `repos:` set, a tool is repo-scoped, repo-less-safe, or a global
 * search.  Repo-less and search tools are refused unless the catalogue
 * lists the tool as repo-less-safe.  A tool this table does not name is
 * refused too: a forge that adds a tool later does not widen the grant.
 */

#include "clawtilla.h"
#include "integration/clawt-connector-relay.h"

#include <string.h>

#define CLAWT_REPO_MAX_SEGMENTS  (16)
#define CLAWT_REPO_MAX_SEGMENT   (255)
#define CLAWT_REPO_MAX_CANON     (512)
#define CLAWT_REPO_MAX_ID_DIGITS (20)
#define CLAWT_REPO_MAX_RAW       (2048)
#define CLAWT_REPO_LIST_SHOWN    (32)

enum {
    REPO_PAIR = 1,
    REPO_ID,
    REPO_SAFE,
    REPO_SEARCH
};

typedef struct {
    const gchar *name;
    gint         kind;
} RepoTool;

typedef struct {
    const gchar *id;
    gboolean     casefold;
    gboolean     numeric_ids;
    const RepoTool *tools;
} RepoPack;

#define T_PAIR(name)   { name, REPO_PAIR }
#define T_ID(name)     { name, REPO_ID }
#define T_SAFE(name)   { name, REPO_SAFE }
#define T_SEARCH(name) { name, REPO_SEARCH }

/*
 * GitHub MCP (github-mcp-server).  Scoped tools take `owner` and `repo`.
 * `repository` and `full_name`, when a call also sends them, have to be
 * the same repository.  Search, gist, notification-by-id, org, project
 * and "create somewhere new" tools are not pinned to one repository.
 * `create_issue` is the name the grant is written in; current servers
 * also expose `issue_write`.
 */
static const RepoTool github_tools[] = {
    T_SAFE("get_me"),
    T_SAFE("list_notifications"),
    T_SAFE("github_support_docs_search"),
    T_SAFE("list_available_automation_tools"),
    T_SAFE("list_available_automation_triggers"),
    T_SAFE("run_secret_scanning"),

    T_SEARCH("get_team_members"),
    T_SEARCH("get_teams"),
    T_SEARCH("get_copilot_session_events"),
    T_SEARCH("get_copilot_task_status"),
    T_SEARCH("list_automation_groups"),
    T_SEARCH("get_copilot_space"),
    T_SEARCH("list_copilot_spaces"),
    T_SEARCH("create_repository"),
    T_SEARCH("fork_repository"),
    T_SEARCH("search_code"),
    T_SEARCH("search_commits"),
    T_SEARCH("search_repositories"),
    T_SEARCH("search_issues"),
    T_SEARCH("semantic_issues_search"),
    T_SEARCH("search_pull_requests"),
    T_SEARCH("create_gist"),
    T_SEARCH("get_gist"),
    T_SEARCH("list_gists"),
    T_SEARCH("update_gist"),
    T_SEARCH("dismiss_notification"),
    T_SEARCH("get_notification_details"),
    T_SEARCH("manage_notification_subscription"),
    T_SEARCH("mark_all_notifications_read"),
    T_SEARCH("search_orgs"),
    T_SEARCH("projects_get"),
    T_SEARCH("projects_list"),
    T_SEARCH("projects_write"),
    T_SEARCH("get_global_security_advisory"),
    T_SEARCH("list_global_security_advisories"),
    T_SEARCH("list_org_repository_security_advisories"),
    T_SEARCH("list_starred_repositories"),
    T_SEARCH("search_users"),

    T_PAIR("get_code_quality_finding"),
    T_PAIR("assign_copilot_to_issue"),
    T_PAIR("create_pull_request_with_copilot"),
    T_PAIR("get_automation"),
    T_PAIR("get_automation_group"),
    T_PAIR("get_automation_revision"),
    T_PAIR("get_automations_configuration_for_repository"),
    T_PAIR("list_automation_revisions"),
    T_PAIR("list_automations"),
    T_PAIR("request_copilot_review"),
    T_PAIR("assign_copilot_to_issue_with_intent"),
    T_PAIR("create_branch"),
    T_PAIR("create_or_update_file"),
    T_PAIR("delete_file"),
    T_PAIR("delete_repository"),
    T_PAIR("get_commit"),
    T_PAIR("get_file_blame"),
    T_PAIR("get_file_contents"),
    T_PAIR("get_latest_release"),
    T_PAIR("get_release_by_tag"),
    T_PAIR("get_tag"),
    T_PAIR("list_branches"),
    T_PAIR("list_commits"),
    T_PAIR("list_releases"),
    T_PAIR("list_repository_collaborators"),
    T_PAIR("list_tags"),
    T_PAIR("push_files"),
    T_PAIR("get_repository_tree"),
    T_PAIR("custom_properties_read"),
    T_PAIR("custom_properties_write"),
    T_PAIR("repository_ruleset_read"),
    T_PAIR("add_issue_comment"),
    T_PAIR("find_duplicate"),
    T_PAIR("get_label"),
    T_PAIR("issue_dependency_read"),
    T_PAIR("issue_dependency_write"),
    T_PAIR("issue_read"),
    T_PAIR("issue_write"),
    T_PAIR("list_issue_fields"),
    T_PAIR("list_issue_types"),
    T_PAIR("list_issues"),
    T_PAIR("semantic_issue_similarity_search"),
    T_PAIR("sub_issue_write"),
    T_PAIR("create_issue"),
    T_PAIR("get_issue"),
    T_PAIR("update_issue"),
    T_PAIR("add_comment_to_pending_review"),
    T_PAIR("add_reply_to_pull_request_comment"),
    T_PAIR("create_pull_request"),
    T_PAIR("list_pull_requests"),
    T_PAIR("merge_pull_request"),
    T_PAIR("pull_request_read"),
    T_PAIR("pull_request_review_write"),
    T_PAIR("update_pull_request"),
    T_PAIR("update_pull_request_branch"),
    T_PAIR("get_pull_request"),
    T_PAIR("actions_get"),
    T_PAIR("actions_list"),
    T_PAIR("actions_run_trigger"),
    T_PAIR("get_job_logs"),
    T_PAIR("get_code_scanning_alert"),
    T_PAIR("list_code_scanning_alerts"),
    T_PAIR("get_dependabot_alert"),
    T_PAIR("list_dependabot_alerts"),
    T_PAIR("get_discussion"),
    T_PAIR("get_discussion_comments"),
    T_PAIR("list_discussion_categories"),
    T_PAIR("list_discussions"),
    T_PAIR("label_write"),
    T_PAIR("list_label"),
    T_PAIR("manage_repository_notification_subscription"),
    T_PAIR("get_secret_scanning_alert"),
    T_PAIR("list_secret_scanning_alerts"),
    T_PAIR("check_dependency_vulnerabilities"),
    T_PAIR("list_repository_security_advisories"),
    T_PAIR("star_repository"),
    T_PAIR("unstar_repository"),
    { NULL, 0 }
};

/*
 * GitLab's own MCP.  A scoped tool names the project as `id`,
 * `project_id`, `project_path` or `url` (a path, or a numeric id written
 * in the allowlist).  `source_project_id` and `target_project_id` are a
 * second and third project and each has to be listed.  Search, group,
 * todo and Duo tools are not a single project.
 */
static const RepoTool gitlab_tools[] = {
    T_SAFE("get_mcp_server_version"),
    T_SAFE("get_user"),
    T_SAFE("list_todos"),

    T_SEARCH("search"),
    T_SEARCH("search_labels"),
    T_SEARCH("semantic_search"),
    T_SEARCH("list_projects"),
    T_SEARCH("list_groups"),
    T_SEARCH("list_user_events"),
    T_SEARCH("get_group"),
    T_SEARCH("fork_repository"),
    T_SEARCH("save_todo"),
    T_SEARCH("list_work_item_saved_views"),
    T_SEARCH("get_saved_view_work_items"),
    T_SEARCH("get_work_item_types"),
    T_SEARCH("validate_ci_file"),
    T_SEARCH("list_duo_agents_and_flows"),
    T_SEARCH("start_duo_session"),
    T_SEARCH("list_duo_sessions"),
    T_SEARCH("get_duo_session"),
    T_SEARCH("send_duo_session_input"),
    T_SEARCH("query_graph"),
    T_SEARCH("get_orbit_context"),

    T_ID("get_project"),
    T_ID("save_project"),
    T_ID("list_project_members"),
    T_ID("list_milestones"),
    T_ID("save_note"),
    T_ID("get_pages_content"),
    T_ID("save_merge_request"),
    T_ID("get_merge_request"),
    T_ID("list_merge_requests"),
    T_ID("get_merge_request_commits"),
    T_ID("get_merge_request_diffs"),
    T_ID("get_merge_request_pipelines"),
    T_ID("get_merge_request_conflicts"),
    T_ID("get_merge_request_notes"),
    T_ID("save_merge_request_review"),
    T_ID("accept_merge_request"),
    T_ID("apply_suggestion"),
    T_ID("get_work_item"),
    T_ID("get_workitem_notes"),
    T_ID("link_work_items"),
    T_ID("save_work_item"),
    T_ID("list_work_items"),
    T_ID("create_issue"),
    T_ID("get_issue"),
    T_ID("add_branch"),
    T_ID("list_branches"),
    T_ID("get_repository_file"),
    T_ID("list_repository_tree"),
    T_ID("get_commit"),
    T_ID("list_commits"),
    T_ID("list_releases"),
    T_ID("list_tags"),
    T_ID("add_commit"),
    T_ID("get_pipeline"),
    T_ID("get_pipeline_jobs"),
    T_ID("get_job"),
    T_ID("get_artifact_file"),
    T_ID("list_pipelines"),
    T_ID("list_pipeline_schedules"),
    T_ID("save_pipeline"),
    T_ID("save_pipeline_job"),
    T_ID("delete_pipeline"),
    T_ID("manage_pipeline"),
    T_ID("list_wiki_pages"),
    T_ID("get_wiki_page"),
    T_ID("list_vulnerabilities"),
    T_ID("get_vulnerability"),
    T_ID("save_vulnerability"),
    T_ID("attach_scan_profile"),
    { NULL, 0 }
};

/*
 * Gitea MCP, current consolidated names, plus the issue names an older
 * server and a `tools:` grant still use.  Forgejo's pack points here:
 * the official server speaks the same owner/repo arguments, and a
 * Forgejo token cannot name a repository either.  `issue_write` may
 * also carry `related_owner` and `related_repo`; that is a second
 * repository and has to be listed on its own.
 */
static const RepoTool gitea_tools[] = {
    T_SAFE("get_gitea_mcp_server_version"),
    T_SAFE("get_me"),
    T_SAFE("notification_read"),

    T_SEARCH("get_user_orgs"),
    T_SEARCH("create_organization"),
    T_SEARCH("search_users"),
    T_SEARCH("search_org_teams"),
    T_SEARCH("search_repos"),
    T_SEARCH("search_issues"),
    T_SEARCH("notification_write"),

    T_PAIR("label_read"),
    T_PAIR("label_write"),
    T_PAIR("milestone_read"),
    T_PAIR("milestone_write"),
    T_PAIR("wiki_read"),
    T_PAIR("wiki_write"),
    T_PAIR("timetracking_read"),
    T_PAIR("timetracking_write"),
    T_PAIR("package_read"),
    T_PAIR("package_write"),
    T_PAIR("project_read"),
    T_PAIR("project_write"),
    T_PAIR("list_issues"),
    T_PAIR("issue_read"),
    T_PAIR("issue_write"),
    T_PAIR("create_issue"),
    T_PAIR("add_issue_comment"),
    T_PAIR("create_issue_comment"),
    T_PAIR("get_issue"),
    T_PAIR("list_pull_requests"),
    T_PAIR("pull_request_read"),
    T_PAIR("pull_request_write"),
    T_PAIR("pull_request_review_write"),
    T_PAIR("actions_config_read"),
    T_PAIR("actions_config_write"),
    T_PAIR("actions_run_read"),
    T_PAIR("actions_run_write"),
    T_PAIR("repo_read"),
    T_PAIR("repo_write"),
    T_PAIR("get_repository_tree"),
    T_PAIR("get_file_contents"),
    T_PAIR("get_dir_contents"),
    T_PAIR("create_or_update_file"),
    T_PAIR("delete_file"),
    T_PAIR("branch_read"),
    T_PAIR("branch_write"),
    T_PAIR("tag_read"),
    T_PAIR("tag_write"),
    T_PAIR("commit_read"),
    T_PAIR("commit_write"),
    T_PAIR("release_read"),
    T_PAIR("release_write"),
    { NULL, 0 }
};

static const RepoPack packs[] = {
    { "github",  TRUE,  FALSE, github_tools },
    { "gitlab",  FALSE, TRUE,  gitlab_tools },
    { "gitea",   TRUE,  FALSE, gitea_tools },
    { "forgejo", TRUE,  FALSE, gitea_tools }
};

static const RepoPack *
pack_find(const gchar *provider)
{
    gsize i;

    if (provider == NULL)
        return NULL;

    for (i = 0; i < G_N_ELEMENTS(packs); i++) {
        if (g_strcmp0(packs[i].id, provider) == 0)
            return &packs[i];
    }

    return NULL;
}

static const RepoTool *
tool_find(const RepoPack *pack, const gchar *tool)
{
    gsize i;

    if (pack == NULL || tool == NULL)
        return NULL;

    for (i = 0; pack->tools[i].name != NULL; i++) {
        if (g_strcmp0(pack->tools[i].name, tool) == 0)
            return &pack->tools[i];
    }

    return NULL;
}

gboolean
clawt_connector_repos_catalogue_ok(void)
{
    gsize p;

    for (p = 0; p < G_N_ELEMENTS(packs); p++) {
        const RepoTool *tools = packs[p].tools;
        gsize i;

        if (packs[p].id == NULL || packs[p].id[0] == '\0' || tools == NULL)
            return FALSE;

        for (i = 0; tools[i].name != NULL; i++) {
            gsize j;

            if (tools[i].name[0] == '\0')
                return FALSE;

            if (tools[i].kind < REPO_PAIR || tools[i].kind > REPO_SEARCH)
                return FALSE;

            for (j = i + 1; tools[j].name != NULL; j++) {
                if (g_strcmp0(tools[i].name, tools[j].name) == 0)
                    return FALSE;
            }
        }

        if (i == 0)
            return FALSE;
    }

    return TRUE;
}

/* ── One canonical repository ────────────────────────────────────── */

static gboolean
segment_ok(const gchar *seg, gboolean pattern)
{
    gsize len;
    gsize k;

    if (seg == NULL)
        return FALSE;

    len = strlen(seg);

    if (len == 0 || len > CLAWT_REPO_MAX_SEGMENT)
        return FALSE;

    if (g_strcmp0(seg, ".") == 0 || g_strcmp0(seg, "..") == 0)
        return FALSE;

    if (pattern && g_strcmp0(seg, "**") == 0)
        return TRUE;

    for (k = 0; k < len; k++) {
        gchar c = seg[k];

        if (g_ascii_isalnum(c) || c == '.' || c == '_' || c == '-')
            continue;

        if (pattern && (c == '*' || c == '?'))
            continue;

        return FALSE;
    }

    return TRUE;
}

static gboolean
all_digits(const gchar *seg)
{
    gsize k;

    if (seg == NULL || seg[0] == '\0')
        return FALSE;

    for (k = 0; seg[k] != '\0'; k++) {
        if (seg[k] < '0' || seg[k] > '9')
            return FALSE;
    }

    return TRUE;
}

/*
 * Percent-decode once, trim the ends, and reject anything that is not
 * a repository identity: a second encoding, a slash trick, a scheme,
 * whitespace in the middle, a control, or a non-ASCII byte.
 */
static gboolean
decode_trim(const gchar *raw, GString **out)
{
    GString *text;
    const gchar *p;
    gsize n;

    *out = NULL;

    if (raw == NULL)
        return FALSE;

    n = strlen(raw);

    if (n == 0 || n > CLAWT_REPO_MAX_RAW)
        return FALSE;

    text = g_string_sized_new(n);

    for (p = raw; *p != '\0'; ) {
        if (*p == '%') {
            gint hi;
            gint lo;
            gchar decoded;

            if (!g_ascii_isxdigit(p[1]) || !g_ascii_isxdigit(p[2])) {
                g_string_free(text, TRUE);
                return FALSE;
            }

            hi = g_ascii_xdigit_value(p[1]);
            lo = g_ascii_xdigit_value(p[2]);
            decoded = (gchar)((hi << 4) | lo);

            if (decoded == '\0') {
                g_string_free(text, TRUE);
                return FALSE;
            }

            g_string_append_c(text, decoded);
            p += 3;
        } else if (*p == '\\') {
            g_string_free(text, TRUE);
            return FALSE;
        } else {
            g_string_append_c(text, *p);
            p++;
        }
    }

    if (strchr(text->str, '%') != NULL || strchr(text->str, '\\') != NULL) {
        g_string_free(text, TRUE);
        return FALSE;
    }

    for (p = text->str; *p != '\0'; p++) {
        guchar c = (guchar)*p;

        if (c < 0x20 || c == 0x7f || c >= 0x80) {
            g_string_free(text, TRUE);
            return FALSE;
        }
    }

    while (text->len > 0 && g_ascii_isspace(text->str[0]))
        g_string_erase(text, 0, 1);

    while (text->len > 0 && g_ascii_isspace(text->str[text->len - 1]))
        g_string_truncate(text, text->len - 1);

    if (text->len == 0 || text->len > CLAWT_REPO_MAX_CANON) {
        g_string_free(text, TRUE);
        return FALSE;
    }

    for (p = text->str; *p != '\0'; p++) {
        if (g_ascii_isspace(*p)) {
            g_string_free(text, TRUE);
            return FALSE;
        }
    }

    if (strstr(text->str, "://") != NULL ||
        (text->len >= 2 && text->str[0] == '/' && text->str[1] == '/')) {
        g_string_free(text, TRUE);
        return FALSE;
    }

    *out = text;
    return TRUE;
}

static gboolean
norm_segment(const gchar *raw, gchar **canon)
{
    GString *text = NULL;
    gchar **segs = NULL;
    guint n;
    gboolean ok = FALSE;

    *canon = NULL;

    if (!decode_trim(raw, &text))
        return FALSE;

    if (text->str[0] == '/' || text->str[text->len - 1] == '/') {
        g_string_free(text, TRUE);
        return FALSE;
    }

    segs = g_strsplit(text->str, "/", 3);
    n = g_strv_length(segs);

    if (n == 1 && segment_ok(segs[0], FALSE)) {
        *canon = g_strdup(segs[0]);
        ok = TRUE;
    }

    g_strfreev(segs);
    g_string_free(text, TRUE);
    return ok;
}

/*
 * A repository path is two or more segments.  A numeric id is one
 * all-digit segment, and only when the caller said this forge has
 * project ids (or this is an allowlist pattern of digits).
 */
static gboolean
norm_identity(const gchar *raw,
              gboolean     allow_numeric,
              gchar      **canon,
              gboolean    *numeric)
{
    GString *text = NULL;
    gchar **segs = NULL;
    guint n;
    guint i;
    gboolean ok = FALSE;

    *canon = NULL;
    *numeric = FALSE;

    if (!decode_trim(raw, &text))
        return FALSE;

    if (text->str[0] == '/' || text->str[text->len - 1] == '/') {
        g_string_free(text, TRUE);
        return FALSE;
    }

    segs = g_strsplit(text->str, "/", CLAWT_REPO_MAX_SEGMENTS + 2);
    n = g_strv_length(segs);

    if (n == 0 || n > CLAWT_REPO_MAX_SEGMENTS)
        goto done;

    if (n == 1) {
        if (!allow_numeric || !all_digits(segs[0]) ||
            strlen(segs[0]) > CLAWT_REPO_MAX_ID_DIGITS ||
            !segment_ok(segs[0], FALSE))
            goto done;

        *numeric = TRUE;
        *canon = g_strdup(text->str);
        ok = TRUE;
        goto done;
    }

    for (i = 0; i < n; i++) {
        if (!segment_ok(segs[i], FALSE))
            goto done;
    }

    *canon = g_strdup(text->str);
    ok = TRUE;

done:
    g_strfreev(segs);
    g_string_free(text, TRUE);
    return ok;
}

static gboolean
norm_pattern(const gchar *raw, gchar **canon, gboolean *numeric)
{
    GString *text = NULL;
    gchar **segs = NULL;
    guint n;
    guint i;
    guint stars = 0;
    gboolean ok = FALSE;

    *canon = NULL;
    *numeric = FALSE;

    if (!decode_trim(raw, &text))
        return FALSE;

    if (text->str[0] == '/' || text->str[text->len - 1] == '/') {
        g_string_free(text, TRUE);
        return FALSE;
    }

    segs = g_strsplit(text->str, "/", CLAWT_REPO_MAX_SEGMENTS + 2);
    n = g_strv_length(segs);

    if (n == 0 || n > CLAWT_REPO_MAX_SEGMENTS)
        goto done;

    /*
     * One double-star segment.  Two would make the matcher try every
     * split of the value, and this runs on the relay's loop.
     */
    for (i = 0; i < n; i++) {
        if (!segment_ok(segs[i], TRUE))
            goto done;

        if (g_strcmp0(segs[i], "**") == 0)
            stars++;
    }

    if (stars > 1)
        goto done;

    if (n == 1 && all_digits(segs[0]) &&
        strlen(segs[0]) <= CLAWT_REPO_MAX_ID_DIGITS &&
        strchr(segs[0], '*') == NULL && strchr(segs[0], '?') == NULL) {
        *numeric = TRUE;
    }

    *canon = g_strdup(text->str);
    ok = TRUE;

done:
    g_strfreev(segs);
    g_string_free(text, TRUE);
    return ok;
}

/* ── Globs ───────────────────────────────────────────────────────── */

/*
 * One `*` consumes any run inside this segment, including an empty run.
 * Linear in the two lengths: a pattern is at most one segment long, and
 * this runs on the relay's loop, so it must not backtrack without bound.
 */
static gboolean
seg_glob(const gchar *pattern, const gchar *value)
{
    gsize pl;
    gsize vl;
    gsize pi = 0;
    gsize vi = 0;
    gsize star_p = (gsize)-1;
    gsize star_v = 0;

    pl = strlen(pattern);
    vl = strlen(value);

    if (pl > CLAWT_REPO_MAX_SEGMENT || vl > CLAWT_REPO_MAX_SEGMENT)
        return FALSE;

    while (vi < vl) {
        if (pi < pl && pattern[pi] == '*') {
            star_p = pi;
            star_v = vi;
            pi++;
        } else if (pi < pl && pattern[pi] == value[vi]) {
            pi++;
            vi++;
        } else if (star_p != (gsize)-1) {
            pi = star_p + 1;
            star_v++;
            vi = star_v;
        } else {
            return FALSE;
        }
    }

    while (pi < pl && pattern[pi] == '*')
        pi++;

    return pi == pl;
}

static gboolean
path_match(gchar **pattern,
           guint   n_pattern,
           gchar **value,
           guint   n_value)
{
    guint pi = 0;
    guint vi = 0;

    while (pi < n_pattern) {
        if (g_strcmp0(pattern[pi], "**") == 0) {
            guint take;

            /* One or more segments, never zero, and never a numeric id
             * (the caller does not ask this for a numeric id). */
            if (pi + 1 == n_pattern)
                return vi < n_value;

            for (take = 1; vi + take <= n_value; take++) {
                if (path_match(pattern + pi + 1, n_pattern - pi - 1,
                               value + vi + take, n_value - vi - take))
                    return TRUE;
            }

            return FALSE;
        }

        if (vi >= n_value)
            return FALSE;

        if (!seg_glob(pattern[pi], value[vi]))
            return FALSE;

        pi++;
        vi++;
    }

    return vi == n_value;
}

static gboolean
paths_match(const gchar *pattern, const gchar *value)
{
    gchar **pseg;
    gchar **vseg;
    gboolean ok;

    pseg = g_strsplit(pattern, "/", CLAWT_REPO_MAX_SEGMENTS + 1);
    vseg = g_strsplit(value, "/", CLAWT_REPO_MAX_SEGMENTS + 1);
    ok = path_match(pseg, g_strv_length(pseg), vseg, g_strv_length(vseg));
    g_strfreev(pseg);
    g_strfreev(vseg);
    return ok;
}

static gboolean
on_list(const RepoPack *pack,
        GStrv           repos,
        const gchar    *canon,
        gboolean        numeric)
{
    gsize i;

    for (i = 0; repos[i] != NULL; i++) {
        gchar *pattern = NULL;
        gboolean pattern_numeric = FALSE;
        gboolean matched = FALSE;

        if (!norm_pattern(repos[i], &pattern, &pattern_numeric))
            continue;

        if (numeric) {
            matched = pattern_numeric && g_strcmp0(pattern, canon) == 0;
        } else if (!pattern_numeric) {
            if (pack->casefold) {
                gchar *folded_pattern = g_ascii_strdown(pattern, -1);
                gchar *folded_canon = g_ascii_strdown(canon, -1);

                matched = paths_match(folded_pattern, folded_canon);
                g_free(folded_pattern);
                g_free(folded_canon);
            } else {
                matched = paths_match(pattern, canon);
            }
        }

        g_free(pattern);

        if (matched)
            return TRUE;
    }

    return FALSE;
}

/* ── Arguments ───────────────────────────────────────────────────── */

static gboolean
deny_take(gchar **refusal, gchar *text)
{
    if (refusal != NULL)
        *refusal = text;
    else
        g_free(text);

    return FALSE;
}

static gchar *
allowlist_text(GStrv repos)
{
    GString *text = g_string_new("");
    guint n;

    for (n = 0; repos[n] != NULL && n < CLAWT_REPO_LIST_SHOWN; n++) {
        if (n > 0)
            g_string_append(text, ", ");

        g_string_append(text, repos[n]);
    }

    if (repos[n] != NULL)
        g_string_append(text, ", ...");

    return g_string_free(text, FALSE);
}

static gboolean
deny_missing(gchar **refusal, const gchar *tool, const gchar *list)
{
    return deny_take(refusal, g_strdup_printf(
        "%s does not name a repository this connector knows how to read. "
        "This connector's repository allowlist is (%s).",
        tool, list));
}

static gboolean
deny_bad(gchar **refusal, const gchar *tool, const gchar *list)
{
    return deny_take(refusal, g_strdup_printf(
        "%s has an argument that is not a repository name. "
        "This connector's repository allowlist is (%s).",
        tool, list));
}

static gboolean
deny_off(gchar **refusal,
         const gchar *tool,
         const gchar *canon,
         const gchar *list)
{
    return deny_take(refusal, g_strdup_printf(
        "%s calls repository '%s', which is not on this connector's "
        "repository allowlist (%s).",
        tool, canon, list));
}

static gboolean
deny_numeric(gchar **refusal,
             const gchar *tool,
             const gchar *canon,
             const gchar *list)
{
    return deny_take(refusal, g_strdup_printf(
        "%s names project id '%s'. Numeric project ids are not resolved "
        "and must be listed on the repository allowlist (%s).",
        tool, canon, list));
}

static gboolean
deny_disagree(gchar **refusal,
              const gchar *tool,
              const gchar *left,
              const gchar *right,
              const gchar *list)
{
    return deny_take(refusal, g_strdup_printf(
        "%s names more than one repository ('%s' and '%s') and they are "
        "not the same. This connector's repository allowlist is (%s).",
        tool, left, right, list));
}

static gboolean
deny_search(gchar **refusal, const gchar *tool, const gchar *list)
{
    return deny_take(refusal, g_strdup_printf(
        "%s is a global search, which is not allowed while a repository "
        "allowlist is set (%s).",
        tool, list));
}

static gboolean
deny_unknown(gchar **refusal, const gchar *tool, const gchar *list)
{
    return deny_take(refusal, g_strdup_printf(
        "%s is not listed as safe to call without a repository, and a "
        "repository allowlist is set (%s).",
        tool, list));
}

static gboolean
require_listed(const RepoPack *pack,
               GStrv           repos,
               const gchar    *tool,
               const gchar    *list,
               const gchar    *canon,
               gboolean        numeric,
               gchar         **refusal)
{
    if (on_list(pack, repos, canon, numeric))
        return TRUE;

    if (numeric)
        return deny_numeric(refusal, tool, canon, list);

    return deny_off(refusal, tool, canon, list);
}

/*
 * A present value that is not a string or an integer is not a repository
 * name.  Absent is not an error; the caller decides whether the field
 * was required.
 */
static gboolean
take_string(JsonObject  *arguments,
            const gchar *key,
            gboolean    *present,
            gchar      **text)
{
    JsonNode *node;
    GType type;

    *present = FALSE;
    *text = NULL;

    if (arguments == NULL || !json_object_has_member(arguments, key))
        return TRUE;

    *present = TRUE;
    node = json_object_get_member(arguments, key);

    if (node == NULL || json_node_is_null(node))
        return FALSE;

    if (json_node_get_node_type(node) != JSON_NODE_VALUE)
        return FALSE;

    type = json_node_get_value_type(node);

    if (type == G_TYPE_STRING) {
        const gchar *value = json_node_get_string(node);

        if (value == NULL)
            return FALSE;

        *text = g_strdup(value);
        return TRUE;
    }

    if (type == G_TYPE_INT64) {
        *text = g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
        return TRUE;
    }

    return FALSE;
}

typedef enum {
    FIELD_ABSENT = 0,
    FIELD_BAD,
    FIELD_OK
} FieldState;

static FieldState
read_segment_field(JsonObject  *arguments,
                   const gchar *key,
                   gchar      **canon)
{
    gboolean present = FALSE;
    gchar *raw = NULL;
    FieldState state = FIELD_BAD;

    *canon = NULL;

    if (!take_string(arguments, key, &present, &raw))
        return FIELD_BAD;

    if (!present)
        return FIELD_ABSENT;

    if (norm_segment(raw, canon))
        state = FIELD_OK;

    g_free(raw);
    return state;
}

static FieldState
read_identity_field(JsonObject  *arguments,
                    const gchar *key,
                    gboolean     allow_numeric,
                    gchar      **canon,
                    gboolean    *numeric)
{
    gboolean present = FALSE;
    gchar *raw = NULL;
    FieldState state = FIELD_BAD;

    *canon = NULL;
    *numeric = FALSE;

    if (!take_string(arguments, key, &present, &raw))
        return FIELD_BAD;

    if (!present)
        return FIELD_ABSENT;

    if (norm_identity(raw, allow_numeric, canon, numeric))
        state = FIELD_OK;

    g_free(raw);
    return state;
}

typedef enum {
    PAIR_ABSENT = 0,
    PAIR_OK,
    PAIR_BAD,
    PAIR_HALF
} PairState;

static PairState
read_pair(JsonObject  *arguments,
          const gchar *owner_key,
          const gchar *repo_key,
          gchar      **canon)
{
    gchar *owner = NULL;
    gchar *repo = NULL;
    FieldState owner_state;
    FieldState repo_state;

    *canon = NULL;
    owner_state = read_segment_field(arguments, owner_key, &owner);
    repo_state = read_segment_field(arguments, repo_key, &repo);

    if (owner_state == FIELD_BAD || repo_state == FIELD_BAD) {
        g_free(owner);
        g_free(repo);
        return PAIR_BAD;
    }

    if (owner_state == FIELD_ABSENT && repo_state == FIELD_ABSENT)
        return PAIR_ABSENT;

    if (owner_state == FIELD_ABSENT || repo_state == FIELD_ABSENT) {
        g_free(owner);
        g_free(repo);
        return PAIR_HALF;
    }

    *canon = g_strdup_printf("%s/%s", owner, repo);
    g_free(owner);
    g_free(repo);
    return PAIR_OK;
}

static gboolean
same_repo(const RepoPack *pack, const gchar *left, const gchar *right)
{
    if (pack->casefold)
        return g_ascii_strcasecmp(left, right) == 0;

    return g_strcmp0(left, right) == 0;
}

static void
note_canon(const RepoPack *pack,
           gchar         **primary,
           gboolean       *set,
           gboolean       *primary_numeric,
           gchar         **other,
           const gchar    *canon,
           gboolean        numeric)
{
    if (!*set) {
        *primary = g_strdup(canon);
        *primary_numeric = numeric;
        *set = TRUE;
        return;
    }

    if (!same_repo(pack, *primary, canon) && *other == NULL)
        *other = g_strdup(canon);
}

static gboolean
any_identity(JsonObject *arguments)
{
    const gchar *keys[] = {
        "owner", "repo", "repository", "full_name", "url",
        "id", "project_id", "project_path",
        "related_owner", "related_repo",
        "source_project_id", "target_project_id",
        NULL
    };
    guint i;

    if (arguments == NULL)
        return FALSE;

    for (i = 0; keys[i] != NULL; i++) {
        if (json_object_has_member(arguments, keys[i]))
            return TRUE;
    }

    return FALSE;
}

/*
 * Whether `id` is the number of something in the repository -- a label, a
 * milestone, a release -- and not a repository.  It is on a tool that
 * names its repository by owner and repo, on a forge where a repository
 * is never a number (gitlab's `id` is the project, and stays judged).
 */
static gboolean
id_is_a_record(const RepoPack *pack, JsonObject *arguments)
{
    g_autofree gchar *text = NULL;
    gboolean present = FALSE;

    return !pack->numeric_ids &&
           take_string(arguments, "id", &present, &text) && present &&
           text != NULL && *text != '\0' && all_digits(text);
}

enum {
    MODE_PAIR = 1,
    MODE_ID,
    MODE_SAFE
};

static gboolean
note_identity_key(const RepoPack *pack,
                  JsonObject     *arguments,
                  const gchar    *key,
                  gboolean        allow_numeric,
                  gchar         **primary,
                  gboolean       *set,
                  gboolean       *primary_numeric,
                  gchar         **other,
                  gboolean       *bad)
{
    gchar *canon = NULL;
    gboolean numeric = FALSE;
    FieldState state;

    state = read_identity_field(arguments, key, allow_numeric,
                                &canon, &numeric);

    if (state == FIELD_BAD) {
        g_free(canon);
        *bad = TRUE;
        return FALSE;
    }

    if (state == FIELD_OK)
        note_canon(pack, primary, set, primary_numeric, other,
                   canon, numeric);

    g_free(canon);
    return state == FIELD_OK;
}

static gboolean
admit_mode(const RepoPack *pack,
           GStrv           repos,
           const gchar    *tool,
           JsonObject     *arguments,
           gchar         **refusal,
           gint            mode)
{
    g_autofree gchar *list = allowlist_text(repos);
    g_autofree gchar *primary = NULL;
    g_autofree gchar *other = NULL;
    gboolean set = FALSE;
    gboolean primary_numeric = FALSE;
    gchar *path = NULL;
    PairState pair;
    gboolean saw_id = FALSE;
    gboolean bad = FALSE;
    const gchar *id_keys[] = {
        "id", "project_id", "project_path", "url", NULL
    };
    const gchar *alias_keys[] = { "repository", "full_name", NULL };
    guint i;

    if (mode == MODE_SAFE && !any_identity(arguments))
        return TRUE;

    pair = read_pair(arguments, "owner", "repo", &path);

    if (pair == PAIR_BAD) {
        g_free(path);
        return deny_bad(refusal, tool, list);
    }

    if (pair == PAIR_HALF) {
        g_free(path);
        return deny_missing(refusal, tool, list);
    }

    if (mode == MODE_PAIR && pair != PAIR_OK) {
        g_free(path);
        return deny_missing(refusal, tool, list);
    }

    if (pair == PAIR_OK)
        note_canon(pack, &primary, &set, &primary_numeric, &other,
                   path, FALSE);

    g_free(path);
    path = NULL;

    for (i = 0; id_keys[i] != NULL; i++) {
        if (mode == MODE_PAIR && g_strcmp0(id_keys[i], "id") == 0 &&
            id_is_a_record(pack, arguments))
            continue;

        if (note_identity_key(pack, arguments, id_keys[i],
                              pack->numeric_ids, &primary, &set,
                              &primary_numeric, &other, &bad))
            saw_id = TRUE;

        if (bad)
            return deny_bad(refusal, tool, list);
    }

    if (mode == MODE_ID && !saw_id)
        return deny_missing(refusal, tool, list);

    for (i = 0; alias_keys[i] != NULL; i++) {
        note_identity_key(pack, arguments, alias_keys[i], FALSE,
                          &primary, &set, &primary_numeric, &other, &bad);

        if (bad)
            return deny_bad(refusal, tool, list);
    }

    if (other != NULL)
        return deny_disagree(refusal, tool, primary, other, list);

    if (!set) {
        /*
         * A safe tool may still name a repository through the related
         * or source/target pairs below.  A scoped tool that got here
         * without a canon already returned.
         */
        if (mode != MODE_SAFE)
            return deny_missing(refusal, tool, list);
    } else if (!require_listed(pack, repos, tool, list, primary,
                               primary_numeric, refusal)) {
        return FALSE;
    }

    pair = read_pair(arguments, "related_owner", "related_repo", &path);

    if (pair == PAIR_BAD || pair == PAIR_HALF) {
        g_free(path);

        if (pair == PAIR_BAD)
            return deny_bad(refusal, tool, list);

        return deny_missing(refusal, tool, list);
    }

    if (pair == PAIR_OK &&
        !require_listed(pack, repos, tool, list, path, FALSE, refusal)) {
        g_free(path);
        return FALSE;
    }

    g_free(path);
    path = NULL;

    {
        gchar *source = NULL;
        gchar *target = NULL;
        gboolean source_numeric = FALSE;
        gboolean target_numeric = FALSE;
        gboolean saw_ends = FALSE;
        FieldState source_state;
        FieldState target_state;

        source_state = read_identity_field(arguments, "source_project_id",
                                           pack->numeric_ids, &source,
                                           &source_numeric);
        target_state = read_identity_field(arguments, "target_project_id",
                                           pack->numeric_ids, &target,
                                           &target_numeric);

        if (source_state == FIELD_BAD || target_state == FIELD_BAD) {
            g_free(source);
            g_free(target);
            return deny_bad(refusal, tool, list);
        }

        if ((source_state == FIELD_OK) != (target_state == FIELD_OK)) {
            g_free(source);
            g_free(target);
            return deny_missing(refusal, tool, list);
        }

        if (source_state == FIELD_OK) {
            saw_ends = TRUE;

            if (!require_listed(pack, repos, tool, list, source,
                                source_numeric, refusal) ||
                !require_listed(pack, repos, tool, list, target,
                                target_numeric, refusal)) {
                g_free(source);
                g_free(target);
                return FALSE;
            }
        }

        g_free(source);
        g_free(target);

        /*
         * A repo-less tool that still carried an identity field, and
         * none of those fields named a whole repository.
         */
        if (mode == MODE_SAFE && !set && pair != PAIR_OK && !saw_ends)
            return deny_missing(refusal, tool, list);
    }

    return TRUE;
}

gboolean
clawt_connector_repos_admit(const gchar *provider,
                            GStrv        repos,
                            const gchar *tool,
                            JsonObject  *arguments,
                            gchar      **refusal)
{
    const RepoPack *pack;
    const RepoTool *entry;
    g_autofree gchar *list = NULL;
    const gchar *named;

    if (refusal != NULL)
        *refusal = NULL;

    /* Unset and empty are the grant with no repository narrowing. */
    if (repos == NULL || repos[0] == NULL)
        return TRUE;

    named = (tool != NULL && tool[0] != '\0') ? tool : "(unnamed)";
    list = allowlist_text(repos);
    pack = pack_find(provider);
    entry = tool_find(pack, tool);

    if (pack == NULL || entry == NULL)
        return deny_unknown(refusal, named, list);

    if (entry->kind == REPO_SEARCH)
        return deny_search(refusal, named, list);

    if (entry->kind == REPO_SAFE)
        return admit_mode(pack, repos, named, arguments, refusal, MODE_SAFE);

    if (entry->kind == REPO_ID)
        return admit_mode(pack, repos, named, arguments, refusal, MODE_ID);

    return admit_mode(pack, repos, named, arguments, refusal, MODE_PAIR);
}
