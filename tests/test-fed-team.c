/*
 * test-fed-team.c - One team across two fleets (VENTURE #232)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two daemons share a main context, as in test-fed-link.c, linked over
 * the simple daemon connection.  Alpha (A) has a team `web` with a lead
 * that has no agents.tools.federation; Bravo Lab (B) has a worker.
 *
 * Checked:
 *
 *  - on a link A holds at tier trusted, `team.member.add` of
 *    b-worker@bravo-lab is refused, naming the tier;
 *  - at tier owned it is taken, and `team.list` shows it under the
 *    team's `remote_members`, with its fleet and its presence there;
 *  - a remote lead is refused at any tier;
 *  - the lead's clawtilla_delegate to the remote member makes a proxy
 *    task on A and the real one on B, and what the work spends is
 *    charged on B, where it runs -- A's figure for its proxy stays 0
 *    and B reports the spend back in its budget;
 *  - a member of the team may not assign to it, another team's lead
 *    may not either, and a lead cannot reach another fleet's agent that
 *    is not on its team;
 *  - revoking the link marks the member stale (still listed, with the
 *    reason), and a stale member can be neither given work nor added
 *    again -- with nothing written to the config for it;
 *  - an agent that leaves its fleet's roster is stale, and is not once
 *    it is back;
 *  - a timer keeps firing while the team's save is held on the config's
 *    writer and while the delegation crosses to B: neither waits on the
 *    main loop.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include <string.h>

typedef struct {
    gchar        *dir;
    GMainContext *context;
    ClawtDaemon  *a;
    ClawtDaemon  *b;
    ClawtClient  *ca;        /* the operator's client on A */
    ClawtClient  *cb;        /* ... on B */
} Pair;

/*
 * A: a chief, the web team's lead and a member, and the ops team's
 * lead -- none but the chief with tools.federation.  B: a chief and a
 * worker.
 */
static gchar *
daemon_yaml(
    const gchar *dir,
    const gchar *who,
    const gchar *name
){
    g_autofree gchar *agents = NULL;

    if (g_strcmp0(who, "a") == 0)
        agents = g_strdup(
            "teams:\n  - id: web\n    description: \"the web site\"\n"
            "  - id: ops\n    description: \"operations\"\n"
            "agents:\n  - id: a-chief\n    chief_of_staff: true\n"
            "    tools:\n      federation: true\n"
            "    runtime:\n      autostart: false\n"
            "  - id: a-lead\n    team: web\n    team_role: lead\n"
            "    runtime:\n      autostart: false\n"
            "  - id: a-member\n    team: web\n"
            "    runtime:\n      autostart: false\n"
            "  - id: a-ops\n    team: ops\n    team_role: lead\n"
            "    runtime:\n      autostart: false\n");
    else
        agents = g_strdup(
            "agents:\n  - id: b-chief\n    chief_of_staff: true\n"
            "    runtime:\n      autostart: false\n"
            "  - id: b-worker\n    runtime:\n      autostart: false\n");

    return g_strdup_printf(
        "daemon:\n  tailscale: false\n  state_dir: \"%s/%s\"\n"
        "  socket: \"%s/%s.sock\"\n  automation_dir: \"%s/%s-pods\"\n"
        "secrets:\n  dir: \"%s/%s-secrets\"\n"
        "defaults:\n  workspace_root: \"%s/%s-agents\"\n"
        "federation:\n  enabled: true\n  name: \"%s\"\n  owner: \"Owner of %s\"\n"
        "  ping_seconds: 1\n  listen: [\"unix:%s/%s-fed.sock\"]\n"
        "%s",
        dir, who, dir, who, dir, who, dir, who, dir, who, name, name, dir, who, agents);
}

static void
pair_up(
    Pair *p
){
    g_autoptr(GError) error = NULL;
    g_autofree gchar *a_path = NULL;
    g_autofree gchar *b_path = NULL;
    g_autofree gchar *a_yaml = NULL;
    g_autofree gchar *b_yaml = NULL;
    g_autofree gchar *a_sock = NULL;
    g_autofree gchar *b_sock = NULL;

    p->dir = g_dir_make_tmp("clawt-fed-team-XXXXXX", NULL);
    p->context = g_main_context_new();
    g_main_context_push_thread_default(p->context);
    a_path = g_build_filename(p->dir, "a.yaml", NULL);
    b_path = g_build_filename(p->dir, "b.yaml", NULL);
    a_yaml = daemon_yaml(p->dir, "a", "Alpha");
    b_yaml = daemon_yaml(p->dir, "b", "Bravo Lab");
    g_assert_true(g_file_set_contents(a_path, a_yaml, -1, NULL));
    g_assert_true(g_file_set_contents(b_path, b_yaml, -1, NULL));

    p->a = clawt_daemon_new(a_path, p->context);
    clawt_daemon_start(p->a, &error);
    g_assert_no_error(error);
    p->b = clawt_daemon_new(b_path, p->context);
    clawt_daemon_start(p->b, &error);
    g_assert_no_error(error);

    a_sock = g_build_filename(p->dir, "a.sock", NULL);
    b_sock = g_build_filename(p->dir, "b.sock", NULL);
    p->ca = clawt_client_new(a_sock);
    p->cb = clawt_client_new(b_sock);
    g_assert_true(clawt_client_connect(p->ca, &error));
    g_assert_true(clawt_client_connect(p->cb, &error));
}

static void
pair_down(
    Pair *p
){
    clawt_client_disconnect(p->ca);
    clawt_client_disconnect(p->cb);
    g_object_unref(p->ca);
    g_object_unref(p->cb);
    clawt_daemon_stop(p->a);
    clawt_test_daemon_stopped();
    clawt_daemon_stop(p->b);
    clawt_test_daemon_stopped();
    g_object_unref(p->a);
    g_object_unref(p->b);
    while (g_main_context_iteration(p->context, FALSE))
        ;
    g_main_context_pop_thread_default(p->context);
    g_main_context_unref(p->context);
    clawt_test_remove_tree(p->dir);
    g_free(p->dir);
}

static JsonObject *
ask(
    ClawtClient *client,
    const gchar *kind,
    const gchar *json,
    GError     **error
){
    JsonNode *payload = json != NULL ? json_from_string(json, NULL) : NULL;
    g_autoptr(JsonNode) reply = clawt_client_request_full(client, kind, payload, 20, error);

    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return NULL;
    return json_object_ref(json_node_get_object(reply));
}

static gboolean
count_tick(
    gpointer user_data
){
    (*(guint *)user_data)++;
    return G_SOURCE_CONTINUE;
}

/* A 1 ms timer on the daemons' context, counting into @ticks. */
static GSource *
ticker_new(
    Pair  *p,
    guint *ticks
){
    GSource *ticker = g_timeout_source_new(1);

    g_source_set_callback(ticker, count_tick, ticks, NULL);
    g_source_attach(ticker, p->context);
    return ticker;
}

static void
ticker_free(
    GSource *ticker
){
    g_source_destroy(ticker);
    g_source_unref(ticker);
}

/* Iterates until @done(@p, @data) or 15 s, then fails saying @what. */
static void
spin_until(
    Pair        *p,
    gboolean   (*done)(Pair *p, gconstpointer data),
    gconstpointer data,
    const gchar *what
){
    gint64 deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;

    while (!done(p, data)) {
        if (g_get_monotonic_time() > deadline)
            g_error("timed out waiting for %s", what);
        g_main_context_iteration(p->context, FALSE);
        g_usleep(10000);
    }
}

/* Whether A's roster of B names @data (an agent id). */
static gboolean
a_sees(
    Pair          *p,
    gconstpointer  data
){
    g_autofree gchar *ref = g_strdup_printf("%s@bravo-lab", (const gchar *)data);
    g_autofree gchar *stale = clawt_daemon_federation_member_stale(p->a, ref);

    return stale == NULL && clawt_fed_registry_get(p->a->fed_registry, "bravo-lab") != NULL &&
           clawt_fed_registry_get(p->a->fed_registry, "bravo-lab")->tier ==
               CLAWT_FED_TIER_OWNED
        ? TRUE
        : FALSE;
}

/*
 * B invites A at tier owned; A accepts holding B at @a_tier.  Waits
 * until A has B's roster.
 */
static void
link_them(
    Pair        *p,
    const gchar *a_tier
){
    g_autoptr(GError) error = NULL;
    g_autofree gchar *req = NULL;
    g_autofree gchar *accept = NULL;
    g_autoptr(JsonObject) invite = NULL;
    g_autoptr(JsonObject) accepted = NULL;
    gint64 deadline;

    req = g_strdup_printf("{\"tier\":\"owned\",\"endpoint\":\"unix:%s/b.sock#ipc\"}", p->dir);
    invite = ask(p->cb, "federation.invite.create", req, &error);
    g_assert_no_error(error);
    accept = g_strdup_printf("{\"invite\":\"%s\",\"tier\":\"%s\"}",
                             json_object_get_string_member(invite, "uri"), a_tier);
    accepted = ask(p->ca, "federation.invite.accept", accept, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(json_object_get_string_member(accepted, "alias"), ==, "bravo-lab");

    /* The roster arrives with the first hello. */
    deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
    for (;;) {
        g_autoptr(JsonArray) agents = clawt_daemon_federation_remote_agents(p->a);
        guint i;
        gboolean found = FALSE;

        for (i = 0; i < json_array_get_length(agents); i++)
            if (g_strcmp0(json_object_get_string_member(
                              json_array_get_object_element(agents, i), "ref"),
                          "b-worker@bravo-lab") == 0)
                found = TRUE;
        if (found)
            break;
        if (g_get_monotonic_time() > deadline)
            g_error("A never saw B's roster");
        g_main_context_iteration(p->context, FALSE);
        g_usleep(10000);
    }
}

/* A's operator sets the tier A holds B at. */
static void
set_tier(
    Pair        *p,
    const gchar *tier
){
    g_autoptr(GError) error = NULL;
    g_autofree gchar *req = g_strdup_printf("{\"alias\":\"bravo-lab\",\"tier\":\"%s\"}", tier);
    g_autoptr(JsonObject) set = ask(p->ca, "federation.peer.set", req, &error);

    g_assert_no_error(error);
}

/* `team.list`'s entry for @team_id on A. */
static JsonObject *
team_entry(
    Pair        *p,
    const gchar *team_id
){
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) list = ask(p->ca, "team.list", NULL, &error);
    JsonArray *teams;
    guint i;

    g_assert_no_error(error);
    teams = json_object_get_array_member(list, "teams");
    for (i = 0; i < json_array_get_length(teams); i++) {
        JsonObject *team = json_array_get_object_element(teams, i);

        if (g_strcmp0(json_object_get_string_member(team, "id"), team_id) == 0)
            return json_object_ref(team);
    }
    g_error("no team %s in team.list", team_id);
    return NULL;
}

/* @team_id's first remote member on A, or NULL. */
static JsonObject *
first_remote(
    Pair        *p,
    const gchar *team_id
){
    g_autoptr(JsonObject) team = team_entry(p, team_id);
    JsonArray *remote;

    g_assert_true(json_object_has_member(team, "remote_members"));
    remote = json_object_get_array_member(team, "remote_members");
    if (json_array_get_length(remote) == 0)
        return NULL;
    return json_object_ref(json_array_get_object_element(remote, 0));
}

static JsonObject *
add_member(
    Pair        *p,
    const gchar *ref,
    const gchar *team,
    gboolean     lead,
    GError     **error
){
    g_autofree gchar *req = g_strdup_printf("{\"ref\":\"%s\",\"team\":\"%s\",\"lead\":%s}",
                                            ref, team, lead ? "true" : "false");

    return ask(p->ca, "team.member.add", req, error);
}

static gchar *
call_tool(
    ClawtDaemon *daemon,
    const gchar *agent_id,
    const gchar *tool,
    const gchar *arguments,
    gboolean    *is_error
){
    g_autofree gchar *request = g_strdup_printf(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);
    g_autoptr(JsonNode) req = json_from_string(request, NULL);
    g_autoptr(JsonNode) response = clawt_mcp_tools_call(clawt_daemon_get_mcp_tools(daemon),
                                                        agent_id, NULL, req);
    JsonObject *result = json_object_get_object_member(json_node_get_object(response), "result");
    JsonArray *content = json_object_get_array_member(result, "content");

    *is_error = json_object_get_boolean_member_with_default(result, "isError", FALSE);
    return g_strdup(json_object_get_string_member(json_array_get_object_element(content, 0),
                                                  "text"));
}

/* "Delegated to X ... as task T." -> T */
static gchar *
task_id_in(
    const gchar *said
){
    const gchar *at = strstr(said, "as task ");
    const gchar *end;

    g_assert_nonnull(at);
    at += strlen("as task ");
    end = strchr(at, '.');
    g_assert_nonnull(end);
    return g_strndup(at, (gsize)(end - at));
}

/* The task B runs for A's proxy @data, or NULL. */
static ClawtTask *
doer_of(
    Pair        *p,
    const gchar *proxy_id
){
    g_autoptr(GPtrArray) all = clawt_task_manager_list(clawt_daemon_get_tasks(p->b), NULL, TRUE);
    guint i;

    for (i = 0; all != NULL && i < all->len; i++) {
        ClawtTask *task = g_ptr_array_index(all, i);

        if (g_strcmp0(clawt_task_get_remote_task(task), proxy_id) == 0)
            return task;
    }
    return NULL;
}

static gboolean
b_has_doer(
    Pair          *p,
    gconstpointer  data
){
    return doer_of(p, data) != NULL;
}

static gboolean
proxy_completed(
    Pair          *p,
    gconstpointer  data
){
    ClawtTask *task = clawt_task_manager_get(clawt_daemon_get_tasks(p->a), data);

    return task != NULL && clawt_task_get_state(task) == CLAWT_TASK_COMPLETED;
}

/* A's escrow line for B says @data dollars are used. */
static gboolean
escrow_says(
    Pair          *p,
    gconstpointer  data
){
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) shown = ask(p->ca, "federation.peer.show",
                                      "{\"alias\":\"bravo-lab\"}", &error);
    const gchar *escrow = shown != NULL && json_object_has_member(shown, "escrow")
        ? json_object_get_string_member(shown, "escrow") : NULL;

    return escrow != NULL && strstr(escrow, data) != NULL;
}

static gboolean
member_stale_is(
    Pair          *p,
    gconstpointer  data
){
    g_autoptr(JsonObject) member = first_remote(p, "web");

    return member != NULL &&
           json_object_get_boolean_member(member, "stale") == GPOINTER_TO_INT(data);
}

/*
 * Acceptance 1, 2, 3 and 5, and a remote lead: the tier gate, the
 * listing, the lead's delegation to B with its spend on B, and the loop
 * left free throughout.
 */
static void
test_assign_and_delegate(void)
{
    Pair p;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) added = NULL;
    g_autoptr(JsonObject) member = NULL;
    g_autofree gchar *said = NULL;
    g_autofree gchar *proxy_id = NULL;
    g_autofree gchar *real_id = NULL;
    gboolean is_error = FALSE;
    GSource *ticker;
    guint ticks = 0;

    memset(&p, 0, sizeof(p));
    pair_up(&p);
    link_them(&p, "trusted");

    /* 2: not owned, refused, naming the tier. */
    added = add_member(&p, "b-worker@bravo-lab", "web", FALSE, &error);
    g_assert_null(added);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(error->message, "tier trusted"));
    g_clear_error(&error);
    g_assert_null(first_remote(&p, "web"));

    /* A remote lead, refused even on an owned link. */
    set_tier(&p, "owned");
    spin_until(&p, a_sees, "b-worker", "an owned link with b-worker on its roster");
    added = add_member(&p, "b-worker@bravo-lab", "web", TRUE, &error);
    g_assert_null(added);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(error->message, "lead"));
    g_clear_error(&error);

    /* Nobody B does not have. */
    added = add_member(&p, "nobody@bravo-lab", "web", FALSE, &error);
    g_assert_null(added);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
    g_clear_error(&error);

    /*
     * 1 and 5: taken on the owned link.  The save is held on the
     * config's writer for 300 ms, and the 1 ms timer keeps firing all
     * the while: the request waits for the save without the loop doing
     * so.
     */
    clawt_config_set_save_delay_for_testing(clawt_daemon_get_config(p.a), 300);
    ticker = ticker_new(&p, &ticks);
    {
        gint64 started = g_get_monotonic_time();

        added = add_member(&p, "b-worker@bravo-lab", "web", FALSE, &error);
        g_assert_no_error(error);
        g_assert_nonnull(added);
        g_assert_cmpint(g_get_monotonic_time() - started, >=, 250 * 1000);
    }
    ticker_free(ticker);
    clawt_config_set_save_delay_for_testing(clawt_daemon_get_config(p.a), 0);
    g_test_message("ticks while the team save was held: %u", ticks);
    g_assert_cmpuint(ticks, >, 50);

    member = first_remote(&p, "web");
    g_assert_nonnull(member);
    g_assert_cmpstr(json_object_get_string_member(member, "ref"), ==, "b-worker@bravo-lab");
    g_assert_cmpstr(json_object_get_string_member(member, "fleet"), ==, "Bravo Lab");
    g_assert_cmpstr(json_object_get_string_member(member, "tier"), ==, "owned");
    g_assert_false(json_object_get_boolean_member(member, "stale"));
    g_assert_true(json_object_has_member(member, "state"));
    {
        g_autoptr(JsonObject) team = team_entry(&p, "web");
        g_autofree gchar *label = clawt_team_remote_members_label(team);

        /* not counted with the agents this fleet runs */
        g_assert_cmpint(json_object_get_int_member(team, "total"), ==, 2);
        g_assert_true(g_str_has_prefix(label, "b-worker@bravo-lab [Bravo Lab, "));
    }
    /* Written to the team, and only there. */
    {
        g_auto(GStrv) refs = clawt_config_get_team_string_list(
            clawt_daemon_get_config(p.a), "web", CLAWT_TEAM_REMOTE_MEMBERS_KEY);

        g_assert_nonnull(refs);
        g_assert_cmpstr(refs[0], ==, "b-worker@bravo-lab");
        g_assert_null(refs[1]);
    }

    /* The lead's list of teams says so. */
    said = call_tool(p.a, "a-lead", "clawtilla_list_teams", "{}", &is_error);
    g_assert_false(is_error);
    g_assert_nonnull(strstr(said, "From other fleets: b-worker@bravo-lab [Bravo Lab"));
    g_clear_pointer(&said, g_free);

    /* A member does not assign, to a remote member any more than a local one. */
    said = call_tool(p.a, "a-member", "clawtilla_delegate",
                     "{\"agent_id\":\"b-worker@bravo-lab\",\"task\":\"x\"}", &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(said, "not permitted"));
    g_clear_pointer(&said, g_free);

    /* Nor does another team's lead: b-worker is on web, not ops. */
    said = call_tool(p.a, "a-ops", "clawtilla_delegate",
                     "{\"agent_id\":\"b-worker@bravo-lab\",\"task\":\"x\"}", &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(said, "only its lead or the chief of staff"));
    g_clear_pointer(&said, g_free);

    /* The lead reaches B's chief only per task, with tools.federation, which it lacks. */
    said = call_tool(p.a, "a-lead", "clawtilla_delegate",
                     "{\"agent_id\":\"b-chief@bravo-lab\",\"task\":\"x\"}", &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(said, "tools.federation"));
    g_clear_pointer(&said, g_free);

    /*
     * 3 and 5: the lead -- without tools.federation -- delegates to its
     * remote member.  The tool answers at once with the proxy, before B
     * has the task, and the loop keeps turning until it does.
     */
    ticks = 0;
    ticker = ticker_new(&p, &ticks);
    said = call_tool(p.a, "a-lead", "clawtilla_delegate",
                     "{\"agent_id\":\"b-worker@bravo-lab\",\"task\":\"fix the header\"}",
                     &is_error);
    g_assert_false(is_error);
    proxy_id = task_id_in(said);
    g_assert_null(doer_of(&p, proxy_id));
    spin_until(&p, b_has_doer, proxy_id, "B's task for the proxy");
    ticker_free(ticker);
    g_assert_cmpuint(ticks, >, 0);

    {
        ClawtTask *proxy = clawt_task_manager_get(clawt_daemon_get_tasks(p.a), proxy_id);
        ClawtTask *real = doer_of(&p, proxy_id);

        g_assert_cmpstr(clawt_task_get_assignee(proxy), ==, "b-worker@bravo-lab");
        g_assert_cmpstr(clawt_task_get_origin(proxy), ==, "a-lead");
        g_assert_cmpstr(clawt_task_get_remote_peer(proxy), ==, "bravo-lab");
        g_assert_cmpstr(clawt_task_get_assignee(real), ==, "b-worker");
        g_assert_cmpstr(clawt_task_get_origin(real), ==, "fleet:alpha:a-lead");
        real_id = g_strdup(clawt_task_get_id(real));
    }

    /*
     * Its spend: a turn charged on B is booked against B's task, A's
     * figure for the proxy stays nothing, and B reports what A's work
     * has cost back in its budget.
     */
    clawt_daemon_tree_charge(p.b, real_id, 0.25);
    g_assert_true(clawt_task_manager_start(clawt_daemon_get_tasks(p.b), real_id));
    g_assert_true(clawt_task_manager_complete(clawt_daemon_get_tasks(p.b), real_id, "done"));
    spin_until(&p, proxy_completed, proxy_id, "the proxy to complete");
    g_assert_cmpfloat_with_epsilon(clawt_loop_guard_get_task_spend(p.b->guard, real_id), 0.25,
                                   1e-9);
    g_assert_cmpfloat_with_epsilon(clawt_loop_guard_get_task_spend(p.a->guard, proxy_id), 0.0,
                                   1e-9);
    spin_until(&p, escrow_says, "$0.25", "B's budget to report $0.25 used");

    pair_down(&p);
}

/*
 * Acceptance 4: a revoked link leaves the member listed, stale, with the
 * reason; it cannot be given work or added again; nothing is written to
 * the config for it.  And the roster: an agent that leaves it is stale,
 * and back on it is not.
 */
static void
test_stale(void)
{
    Pair p;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) added = NULL;
    g_autoptr(JsonObject) member = NULL;
    g_autofree gchar *said = NULL;
    g_autofree gchar *before = NULL;
    gboolean is_error = FALSE;

    memset(&p, 0, sizeof(p));
    pair_up(&p);
    link_them(&p, "owned");
    spin_until(&p, a_sees, "b-worker", "an owned link with b-worker on its roster");
    added = add_member(&p, "b-worker@bravo-lab", "web", FALSE, &error);
    g_assert_no_error(error);

    /* The roster: b-worker narrows its reach to untrusted fleets and leaves A's view. */
    {
        g_autoptr(JsonObject) set = ask(p.cb, "agent.set",
            "{\"agent\":\"b-worker\",\"key\":\"federation_reach\",\"value\":\"tier:untrusted\"}",
            &error);
        g_assert_no_error(error);
    }
    spin_until(&p, member_stale_is, GINT_TO_POINTER(TRUE), "b-worker to go stale");
    member = first_remote(&p, "web");
    g_assert_nonnull(strstr(json_object_get_string_member(member, "stale_reason"),
                            "no longer on bravo-lab's roster"));
    g_clear_pointer(&member, json_object_unref);
    {
        g_autoptr(JsonObject) set = ask(p.cb, "agent.set",
            "{\"agent\":\"b-worker\",\"key\":\"federation_reach\",\"value\":\"\"}", &error);
        g_assert_no_error(error);
    }
    spin_until(&p, member_stale_is, GINT_TO_POINTER(FALSE), "b-worker to come back");

    /* Revoked. */
    clawt_config_wait_for_saves(clawt_daemon_get_config(p.a));
    before = clawt_config_to_string(clawt_daemon_get_config(p.a));
    {
        g_autoptr(JsonObject) gone = ask(p.ca, "federation.peer.revoke",
                                         "{\"alias\":\"bravo-lab\"}", &error);
        g_assert_no_error(error);
    }
    member = first_remote(&p, "web");
    g_assert_nonnull(member);
    g_assert_cmpstr(json_object_get_string_member(member, "ref"), ==, "b-worker@bravo-lab");
    g_assert_true(json_object_get_boolean_member(member, "stale"));
    g_assert_nonnull(strstr(json_object_get_string_member(member, "stale_reason"), "revoked"));
    {
        g_autoptr(JsonObject) team = team_entry(&p, "web");
        g_autofree gchar *label = clawt_team_remote_members_label(team);

        g_assert_cmpstr(label, ==,
                        "b-worker@bravo-lab [Bravo Lab, stale: the link with bravo-lab is revoked]");
    }

    /* Not assignable: not by the lead, not by the chief, not onto another team. */
    said = call_tool(p.a, "a-lead", "clawtilla_delegate",
                     "{\"agent_id\":\"b-worker@bravo-lab\",\"task\":\"x\"}", &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(said, "stale"));
    g_clear_pointer(&said, g_free);
    said = call_tool(p.a, "a-chief", "clawtilla_delegate",
                     "{\"agent_id\":\"b-worker@bravo-lab\",\"task\":\"x\"}", &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(said, "stale"));
    g_clear_pointer(&said, g_free);
    g_clear_pointer(&added, json_object_unref);
    added = add_member(&p, "b-worker@bravo-lab", "ops", FALSE, &error);
    g_assert_null(added);
    g_assert_nonnull(strstr(error->message, "revoked"));
    g_clear_error(&error);

    /* Marking it stale wrote nothing. */
    {
        g_autofree gchar *after = clawt_config_to_string(clawt_daemon_get_config(p.a));

        g_assert_false(clawt_config_has_unapplied_saves(clawt_daemon_get_config(p.a)));
        g_assert_cmpstr(before, ==, after);
    }

    /* And the operator takes it off. */
    {
        g_autoptr(JsonObject) off = ask(p.ca, "team.member.remove",
                                        "{\"ref\":\"b-worker@bravo-lab\"}", &error);
        g_assert_no_error(error);
    }
    g_assert_null(first_remote(&p, "web"));

    pair_down(&p);
}

/* @agent_id's TOOLS.org on A. */
static gchar *
a_tools_org(
    Pair        *p,
    const gchar *agent_id
){
    g_autofree gchar *path = g_build_filename(p->dir, "a-agents", agent_id,
                                              "TOOLS.org", NULL);
    gchar *text = NULL;

    g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
    return text;
}

typedef struct {
    const gchar *agent;
    const gchar *needle;
    gboolean     present;
} ToolsSays;

static gboolean
tools_org_says(
    Pair          *p,
    gconstpointer  data
){
    const ToolsSays *says = data;
    g_autofree gchar *text = a_tools_org(p, says->agent);

    return (strstr(text, says->needle) != NULL) == says->present;
}

/*
 * VENTURE #370: the "Who is here" table in the lead's and the chief's
 * TOOLS.org follows a remote member being added, going stale and being
 * removed, without the agents starting again.  Every write to those files
 * goes through the render queue, so the roster region can be rewritten
 * as the team changes; a reply to the change waits for it.
 */
static void
test_roster_is_rendered(void)
{
    Pair p;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) added = NULL;
    g_autofree gchar *lead = NULL;
    g_autofree gchar *chief = NULL;
    g_autofree gchar *other_lead = NULL;
    ToolsSays stale = { "a-lead", "STALE, cannot be given work: the link "
                                  "with bravo-lab is revoked", TRUE };
    ToolsSays gone = { "a-lead", "b-worker@bravo-lab", FALSE };

    memset(&p, 0, sizeof(p));
    pair_up(&p);
    link_them(&p, "owned");
    spin_until(&p, a_sees, "b-worker", "an owned link with b-worker on its roster");

    lead = a_tools_org(&p, "a-lead");
    g_assert_null(strstr(lead, "b-worker@bravo-lab"));
    g_clear_pointer(&lead, g_free);

    /* Added: in the table as soon as the operator is told it is done. */
    added = add_member(&p, "b-worker@bravo-lab", "web", FALSE, &error);
    g_assert_no_error(error);
    lead = a_tools_org(&p, "a-lead");
    chief = a_tools_org(&p, "a-chief");
    other_lead = a_tools_org(&p, "a-ops");
    g_assert_nonnull(strstr(lead, "~b-worker@bravo-lab~"));
    g_assert_null(strstr(lead, "STALE"));
    g_assert_nonnull(strstr(chief, "~b-worker@bravo-lab~"));
    /* Another team's lead is not told about this team's members. */
    g_assert_null(strstr(other_lead, "b-worker@bravo-lab"));

    /* Revoked: still listed, and saying why it cannot be given work. */
    {
        g_autoptr(JsonObject) revoked = ask(p.ca, "federation.peer.revoke",
                                            "{\"alias\":\"bravo-lab\"}",
                                            &error);
        g_assert_no_error(error);
    }
    spin_until(&p, tools_org_says, &stale, "the lead's table to say stale");

    /* Taken off: gone from the table. */
    {
        g_autoptr(JsonObject) off = ask(p.ca, "team.member.remove",
                                        "{\"ref\":\"b-worker@bravo-lab\"}",
                                        &error);
        g_assert_no_error(error);
    }
    g_assert_true(tools_org_says(&p, &gone));

    pair_down(&p);
}

/* The pure rules, without a fleet. */
static void
test_rules(void)
{
    g_autofree gchar *why = NULL;

    g_assert_true(clawt_team_may_take_remote("w@lab", CLAWT_FED_TIER_OWNED, "active", FALSE,
                                             &why));
    g_assert_null(why);
    g_assert_false(clawt_team_may_take_remote("w@lab", CLAWT_FED_TIER_LIMITED, "active", FALSE,
                                              &why));
    g_assert_nonnull(strstr(why, "tier limited"));
    g_clear_pointer(&why, g_free);
    g_assert_false(clawt_team_may_take_remote("w@lab", CLAWT_FED_TIER_OWNED, "active", TRUE,
                                              &why));
    g_assert_nonnull(strstr(why, "lead"));
    g_clear_pointer(&why, g_free);
    g_assert_false(clawt_team_may_take_remote("w@lab", CLAWT_FED_TIER_OWNED, "pending", FALSE,
                                              &why));
    g_assert_nonnull(strstr(why, "pending"));
    g_clear_pointer(&why, g_free);
    g_assert_false(clawt_team_may_take_remote("w@lab", CLAWT_FED_TIER_OWNED, NULL, FALSE, &why));
    g_clear_pointer(&why, g_free);
    g_assert_false(clawt_team_may_take_remote("not a ref", CLAWT_FED_TIER_OWNED, "active", FALSE,
                                              &why));
    g_clear_pointer(&why, g_free);

    /* Two teams with one ref is a warning naming the one that keeps it. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "teams:\n"
            "  - id: web\n    remote_members: [\"w@lab\"]\n"
            "  - id: ops\n    remote_members: [\"w@lab\", \"bad ref\"]\n", &error);
        g_auto(GStrv) warnings = NULL;
        g_autofree gchar *team = NULL;
        g_autofree gchar *joined = NULL;

        g_assert_no_error(error);
        team = clawt_team_of_remote(config, "w@lab");
        g_assert_cmpstr(team, ==, "web");
        g_assert_false(clawt_team_validate_fleet(config, &warnings));
        joined = g_strjoinv("\n", warnings);
        g_assert_nonnull(strstr(joined, "'w@lab' is a remote member of both 'web' and 'ops'"));
        g_assert_nonnull(strstr(joined, "'bad ref'"));
    }
}

int
main(int argc, char *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/fed-team/rules", test_rules);
    g_test_add_func("/fed-team/assign-and-delegate", test_assign_and_delegate);
    g_test_add_func("/fed-team/stale", test_stale);
    g_test_add_func("/fed-team/roster-is-rendered", test_roster_is_rendered);

    return g_test_run();
}
