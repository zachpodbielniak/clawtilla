/*
 * test-fed-roster.c - What an owned link shows of the other fleet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #233.  Two fleets in one process, linked over the federation
 * listener (a unix socket): B grants A "trusted", A grants B "owned".
 *
 * Checked:
 *  - over the owned link B's mirror of A carries each agent's role,
 *    a bounded description and model, its computer kind, and each
 *    team's lead; over the trusted link A's mirror of B carries none of
 *    them -- exactly the fields it had before -- and switching
 *    see_details off on the owned link takes them away again;
 *  - the receiving side drops an over-long description or model, an
 *    unknown role or computer, and a lead id that is invalid or names
 *    nobody in the roster;
 *  - agent.list's fleets[] carries teams[].lead and the open tasks this
 *    fleet handed that fleet, and the client model (clawt_fed_*) draws
 *    the lead badge, the details and those tasks from it;
 *  - a 500-agent roster is built off the main loop: a timer on the main
 *    context keeps firing while the build is in progress.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include <string.h>

#define LONG_TEXT_CHARS (400)
#define MANY_AGENTS (500)

typedef struct {
    gchar        *dir;
    GMainContext *context;
    ClawtDaemon  *a;
    ClawtDaemon  *b;
    ClawtClient  *ca;        /* the operator's client on A */
    ClawtClient  *cb;        /* ... on B */
} Pair;

/* A description longer than any roster carries. */
static gchar *
long_text(void)
{
    GString *out = g_string_new(NULL);
    guint i;

    for (i = 0; i < LONG_TEXT_CHARS; i++)
        g_string_append_c(out, (gchar)('a' + (i % 26)));
    return g_string_free(out, FALSE);
}

/*
 * One daemon's configuration.  A has a team with a lead, a member with an
 * over-long description, and -- with @many -- MANY_AGENTS agents in all.
 */
static gchar *
daemon_yaml(
    const gchar *dir,
    const gchar *who,
    const gchar *name,
    gboolean     many
){
    g_autofree gchar *longer = long_text();
    GString *out = g_string_new(NULL);
    guint i;

    g_string_append_printf(out,
        "daemon:\n  tailscale: false\n  state_dir: \"%s/%s\"\n"
        "  socket: \"%s/%s.sock\"\n  automation_dir: \"%s/%s-pods\"\n"
        "secrets:\n  dir: \"%s/%s-secrets\"\n"
        "defaults:\n  workspace_root: \"%s/%s-agents\"\n"
        "federation:\n  enabled: true\n  name: \"%s\"\n  owner: \"Owner of %s\"\n"
        "  ping_seconds: 1\n  listen: [\"unix:%s/%s-fed.sock\"]\n"
        "teams:\n  - id: core\n    name: Core\n  - id: ops\n    name: Ops\n"
        "agents:\n  - id: %s-chief\n    chief_of_staff: true\n"
        "    runtime:\n      autostart: false\n"
        "  - id: %s-lead\n    team: core\n    team_role: lead\n"
        "    description: \"Writes the hard half.\"\n"
        "    model:\n      model: opus-x\n"
        "    computer:\n      type: none\n"
        "    runtime:\n      autostart: false\n"
        "  - id: %s-long\n    team: core\n"
        "    description: \"%s\"\n"
        "    runtime:\n      autostart: false\n"
        "  - id: %s-ops\n    team: ops\n"
        "    runtime:\n      autostart: false\n",
        dir, who, dir, who, dir, who, dir, who, dir, who, name, name, dir, who,
        who, who, who, longer, who);
    for (i = 0; many && i < MANY_AGENTS - 4; i++)
        g_string_append_printf(out,
            "  - id: %s-many-%03u\n    team: ops\n"
            "    description: \"One of many, number %u.\"\n"
            "    runtime:\n      autostart: false\n", who, i, i);
    return g_string_free(out, FALSE);
}

static void
pair_up(
    Pair     *p,
    gboolean  many
){
    g_autoptr(GError) error = NULL;
    g_autofree gchar *a_path = NULL;
    g_autofree gchar *b_path = NULL;
    g_autofree gchar *a_yaml = NULL;
    g_autofree gchar *b_yaml = NULL;
    g_autofree gchar *a_sock = NULL;
    g_autofree gchar *b_sock = NULL;

    p->dir = g_dir_make_tmp("clawt-fedr-XXXXXX", NULL);
    p->context = g_main_context_new();
    g_main_context_push_thread_default(p->context);
    a_path = g_build_filename(p->dir, "a.yaml", NULL);
    b_path = g_build_filename(p->dir, "b.yaml", NULL);
    a_yaml = daemon_yaml(p->dir, "a", "Alpha", many);
    b_yaml = daemon_yaml(p->dir, "b", "Bravo Lab", FALSE);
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
    JsonNode    *payload,
    GError     **error
){
    g_autoptr(JsonNode) reply = clawt_client_request_full(client, kind, payload, 20, error);

    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return NULL;
    return json_object_ref(json_node_get_object(reply));
}

static JsonNode *
payload_of(
    const gchar *json
){
    return json_from_string(json, NULL);
}

/* B invites A as trusted; A accepts, granting B owned. */
static void
link_them(
    Pair *p
){
    g_autoptr(GError) error = NULL;
    g_autofree gchar *req = g_strdup_printf("{\"tier\":\"trusted\",\"endpoint\":\"unix:%s/b-fed.sock\"}",
                                            p->dir);
    g_autoptr(JsonObject) invite = ask(p->cb, "federation.invite.create", payload_of(req), &error);
    g_autofree gchar *accept = NULL;
    g_autoptr(JsonObject) accepted = NULL;

    g_assert_no_error(error);
    accept = g_strdup_printf("{\"invite\":\"%s\",\"tier\":\"owned\"}",
                             json_object_get_string_member(invite, "uri"));
    accepted = ask(p->ca, "federation.invite.accept", payload_of(accept), &error);
    g_assert_no_error(error);
    g_assert_nonnull(accepted);
    g_assert_cmpstr(json_object_get_string_member(accepted, "tier"), ==, "owned");
}

/* @client's agent.list entry for the linked fleet @alias, or NULL. */
static JsonObject *
fleet_of(
    ClawtClient *client,
    const gchar *alias
){
    g_autoptr(JsonObject) list = ask(client, "agent.list", NULL, NULL);
    JsonArray *fleets = list != NULL && json_object_has_member(list, "fleets")
        ? json_object_get_array_member(list, "fleets") : NULL;
    guint i;

    for (i = 0; fleets != NULL && i < json_array_get_length(fleets); i++) {
        JsonObject *fleet = json_array_get_object_element(fleets, i);

        if (g_strcmp0(json_object_get_string_member_with_default(fleet, "alias", ""), alias) == 0)
            return json_object_ref(fleet);
    }
    return NULL;
}

static JsonObject *
agent_in(
    JsonObject  *fleet,
    const gchar *id
){
    JsonArray *agents = fleet != NULL ? json_object_get_array_member(fleet, "agents") : NULL;
    guint i;

    for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
        JsonObject *a = json_array_get_object_element(agents, i);

        if (g_strcmp0(json_object_get_string_member_with_default(a, "id", ""), id) == 0)
            return a;
    }
    return NULL;
}

static JsonObject *
team_in(
    JsonObject  *fleet,
    const gchar *id
){
    JsonArray *teams = fleet != NULL ? json_object_get_array_member(fleet, "teams") : NULL;
    guint i;

    for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
        JsonObject *t = json_array_get_object_element(teams, i);

        if (g_strcmp0(json_object_get_string_member_with_default(t, "id", ""), id) == 0)
            return t;
    }
    return NULL;
}

/* What @check says of @client's mirror of @alias, waited for up to 15 s. */
typedef gboolean (*FleetCheck)(JsonObject *fleet, gpointer data);

static JsonObject *
wait_for_fleet(
    Pair        *p,
    ClawtClient *client,
    const gchar *alias,
    FleetCheck   check,
    gpointer     data,
    const gchar *what
){
    gint64 deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;

    for (;;) {
        JsonObject *fleet = fleet_of(client, alias);

        if (fleet != NULL && check(fleet, data))
            return fleet;
        if (fleet != NULL)
            json_object_unref(fleet);
        if (g_get_monotonic_time() > deadline)
            g_error("timed out waiting for %s", what);
        g_main_context_iteration(p->context, FALSE);
        g_usleep(10000);
    }
}

static gboolean
has_agent(
    JsonObject *fleet,
    gpointer    data
){
    return agent_in(fleet, data) != NULL;
}

static gboolean
agent_has_role(
    JsonObject *fleet,
    gpointer    data
){
    JsonObject *a = agent_in(fleet, data);

    return a != NULL && json_object_has_member(a, "role");
}

static gboolean
agent_has_no_role(
    JsonObject *fleet,
    gpointer    data
){
    JsonObject *a = agent_in(fleet, data);

    return a != NULL && !json_object_has_member(a, "role");
}

/* Only the fields every tier had before VENTURE #233, and the mirror's own. */
static void
assert_plain_agent(
    JsonObject *agent
){
    static const gchar *const allowed[] = {
        "id", "name", "team", "color", "inbox", "state", "busy", "ref", "fleet", NULL
    };
    g_autoptr(GList) members = json_object_get_members(agent);
    GList *l;

    for (l = members; l != NULL; l = l->next)
        if (!g_strv_contains(allowed, l->data))
            g_error("a lower tier's roster carries \"%s\" for %s", (const gchar *)l->data,
                    json_object_get_string_member(agent, "id"));
}

/*
 * Acceptance 1: the owned link carries role, bounded description and
 * model, computer and each team's lead; the trusted one carries none of
 * them; see_details off takes them away.
 */
static void
test_details_by_tier(void)
{
    Pair p;
    g_autoptr(JsonObject) on_b = NULL;
    g_autoptr(JsonObject) on_a = NULL;
    g_autoptr(JsonObject) after = NULL;
    g_autoptr(GError) error = NULL;
    JsonObject *lead;
    JsonObject *longer;
    JsonObject *chief;
    JsonObject *core;
    JsonArray *agents;
    guint i;

    memset(&p, 0, sizeof(p));
    pair_up(&p, FALSE);
    link_them(&p);

    /* B's mirror of A, over A's owned grant to B. */
    on_b = wait_for_fleet(&p, p.cb, "alpha", agent_has_role, (gpointer)"a-lead",
                          "a-lead's role on B");
    lead = agent_in(on_b, "a-lead");
    g_assert_cmpstr(json_object_get_string_member(lead, "role"), ==, "lead");
    g_assert_cmpstr(json_object_get_string_member(lead, "description"), ==,
                    "Writes the hard half.");
    g_assert_cmpstr(json_object_get_string_member(lead, "model"), ==, "opus-x");
    g_assert_cmpstr(json_object_get_string_member(lead, "computer"), ==, "none");
    /* To an agent that lists the fleet, it is said whose words they are. */
    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("agent.list", "t1");
        g_autoptr(JsonNode) reply = NULL;
        g_autofree gchar *text = NULL;

        json_object_set_string_member(json_node_get_object(frame), "acting_agent", "b-lead");
        reply = clawt_daemon_handle_request(p.b, frame);
        text = json_to_string(reply, FALSE);
        g_assert_nonnull(strstr(text, "Writes the hard half. (words of the linked fleet"));
    }
    chief = agent_in(on_b, "a-chief");
    g_assert_nonnull(chief);
    g_assert_cmpstr(json_object_get_string_member(chief, "role"), ==, "member");
    /* The over-long description arrives cut to the bound, never whole. */
    longer = agent_in(on_b, "a-long");
    g_assert_nonnull(longer);
    g_assert_true(json_object_has_member(longer, "description"));
    g_assert_cmpint(g_utf8_strlen(json_object_get_string_member(longer, "description"), -1),
                    <=, 280);
    g_assert_cmpint(g_utf8_strlen(json_object_get_string_member(longer, "description"), -1),
                    <, LONG_TEXT_CHARS);
    core = team_in(on_b, "core");
    g_assert_nonnull(core);
    g_assert_cmpstr(json_object_get_string_member(core, "lead"), ==, "a-lead");
    /* A team with no lead names none. */
    g_assert_false(json_object_has_member(team_in(on_b, "ops"), "lead"));

    /* A's mirror of B, over B's trusted grant to A: today's fields only. */
    on_a = wait_for_fleet(&p, p.ca, "bravo-lab", has_agent, (gpointer)"b-lead", "b-lead on A");
    agents = json_object_get_array_member(on_a, "agents");
    g_assert_cmpuint(json_array_get_length(agents), ==, 4);
    for (i = 0; i < json_array_get_length(agents); i++)
        assert_plain_agent(json_array_get_object_element(agents, i));
    g_assert_nonnull(team_in(on_a, "core"));
    g_assert_false(json_object_has_member(team_in(on_a, "core"), "lead"));

    /* see_details off on the owned link: B's mirror loses them. */
    {
        g_autoptr(JsonObject) r = ask(p.ca, "federation.peer.set",
            payload_of("{\"alias\":\"bravo-lab\",\"grant\":{\"see_details\":\"false\"}}"), &error);
        g_assert_no_error(error);
    }
    after = wait_for_fleet(&p, p.cb, "alpha", agent_has_no_role, (gpointer)"a-lead",
                           "a-lead's role gone on B");
    agents = json_object_get_array_member(after, "agents");
    for (i = 0; i < json_array_get_length(agents); i++)
        assert_plain_agent(json_array_get_object_element(agents, i));
    g_assert_false(json_object_has_member(team_in(after, "core"), "lead"));

    pair_down(&p);
}

/*
 * Acceptance 2: the receiving side keeps a detail only in its shape --
 * an over-long description or model, an unknown role or computer, and a
 * lead that is not a valid id or names nobody in the roster are dropped.
 */
static void
test_sanitize_drops(void)
{
    g_autofree gchar *longer = long_text();
    g_autofree gchar *model = g_strnfill(65, 'm');
    g_autofree gchar *just = g_strnfill(280, 'd');
    g_autofree gchar *raw_text = g_strdup_printf(
        "{\"agents\":["
        "{\"id\":\"good\",\"name\":\"Good\",\"team\":\"core\",\"role\":\"lead\","
        "\"description\":\"%s\",\"model\":\"opus\",\"computer\":\"container\"},"
        "{\"id\":\"bad\",\"name\":\"Bad\",\"team\":\"ops\",\"role\":\"boss\","
        "\"description\":\"%s\",\"model\":\"%s\",\"computer\":\"spaceship\"},"
        "{\"id\":\"plain\",\"name\":\"Plain\",\"team\":\"ghosts\",\"role\":7}"
        "],\"teams\":["
        "{\"id\":\"core\",\"name\":\"Core\",\"lead\":\"good\"},"
        "{\"id\":\"ops\",\"name\":\"Ops\",\"lead\":\"Not An Id!\"},"
        "{\"id\":\"ghosts\",\"name\":\"Ghosts\",\"lead\":\"nobody\"},"
        "{\"id\":\"elsewhere\",\"name\":\"Elsewhere\",\"lead\":\"good\"}"
        "]}", just, longer, model);
    g_autoptr(JsonNode) raw = json_from_string(raw_text, NULL);
    g_autoptr(JsonObject) clean = NULL;
    JsonArray *agents;
    JsonArray *teams;
    JsonObject *good;
    JsonObject *bad;
    JsonObject *plain;

    g_assert_nonnull(raw);
    clean = clawt_daemon_federation_roster_sanitize(json_node_get_object(raw));
    agents = json_object_get_array_member(clean, "agents");
    teams = json_object_get_array_member(clean, "teams");
    g_assert_cmpuint(json_array_get_length(agents), ==, 3);
    g_assert_cmpuint(json_array_get_length(teams), ==, 4);

    /* In shape: kept, a description of exactly the bound included. */
    good = json_array_get_object_element(agents, 0);
    g_assert_cmpstr(json_object_get_string_member(good, "role"), ==, "lead");
    g_assert_cmpstr(json_object_get_string_member(good, "description"), ==, just);
    g_assert_cmpstr(json_object_get_string_member(good, "model"), ==, "opus");
    g_assert_cmpstr(json_object_get_string_member(good, "computer"), ==, "container");

    /* Out of shape: the agent stays, the details go. */
    bad = json_array_get_object_element(agents, 1);
    g_assert_cmpstr(json_object_get_string_member(bad, "id"), ==, "bad");
    g_assert_false(json_object_has_member(bad, "role"));
    g_assert_false(json_object_has_member(bad, "description"));
    g_assert_false(json_object_has_member(bad, "model"));
    g_assert_false(json_object_has_member(bad, "computer"));
    plain = json_array_get_object_element(agents, 2);
    g_assert_false(json_object_has_member(plain, "role"));

    /* A lead: a valid id, listed, and in that team. */
    g_assert_cmpstr(json_object_get_string_member(json_array_get_object_element(teams, 0), "lead"),
                    ==, "good");
    g_assert_false(json_object_has_member(json_array_get_object_element(teams, 1), "lead"));
    g_assert_false(json_object_has_member(json_array_get_object_element(teams, 2), "lead"));
    g_assert_false(json_object_has_member(json_array_get_object_element(teams, 3), "lead"));
}

static gboolean
core_has_lead(
    JsonObject *fleet,
    gpointer    data
){
    JsonObject *core = team_in(fleet, "core");

    (void)data;
    return core != NULL && json_object_has_member(core, "lead");
}

static gboolean
has_tasks(
    JsonObject *fleet,
    gpointer    data
){
    JsonArray *tasks = json_object_has_member(fleet, "tasks")
        ? json_object_get_array_member(fleet, "tasks") : NULL;

    return tasks != NULL && json_array_get_length(tasks) == GPOINTER_TO_UINT(data);
}

/*
 * Acceptance 3: agent.list's fleets[] carries teams[].lead and the open
 * tasks this fleet handed that fleet -- not work it took from it, not
 * finished work -- and the client model draws them.
 */
static void
test_fleet_lead_and_tasks(void)
{
    Pair p;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) fleet = NULL;
    g_autoptr(JsonObject) gone = NULL;
    g_autoptr(GPtrArray) handed = NULL;
    g_autofree gchar *line = NULL;
    g_autofree gchar *details = NULL;
    g_autofree gchar *from_a = clawt_fed_sender_id("alpha", "a-chief");
    ClawtTask *proxy;
    ClawtTask *inbound;
    ClawtTask *other;

    memset(&p, 0, sizeof(p));
    pair_up(&p, FALSE);
    link_them(&p);

    /* A proxy on B for work handed to A, one for another fleet, and one A handed B. */
    proxy = clawt_task_manager_create(p.b->tasks, "b-chief", "a-lead@alpha",
                                      "Port the parser", NULL, &error);
    g_assert_no_error(error);
    clawt_task_set_title(proxy, "Port the parser");
    clawt_task_set_remote(proxy, "alpha", clawt_task_get_id(proxy));
    other = clawt_task_manager_create(p.b->tasks, "b-chief", "x-lead@elsewhere",
                                      "Not for alpha", NULL, &error);
    g_assert_no_error(error);
    clawt_task_set_remote(other, "elsewhere", clawt_task_get_id(other));
    inbound = clawt_task_manager_create(p.b->tasks, from_a, "b-lead", "Done for alpha", NULL,
                                        &error);
    g_assert_no_error(error);
    clawt_task_set_remote(inbound, "alpha", "task-on-alpha");

    fleet = wait_for_fleet(&p, p.cb, "alpha", core_has_lead, NULL, "core's lead on B");
    g_assert_cmpstr(json_object_get_string_member(team_in(fleet, "core"), "lead"), ==, "a-lead");
    json_object_unref(g_steal_pointer(&fleet));
    fleet = wait_for_fleet(&p, p.cb, "alpha", has_tasks, GUINT_TO_POINTER(1), "one handed task");

    /* The client model: the tasks, a line for each, the lead and the details. */
    handed = clawt_fed_fleet_tasks(fleet);
    g_assert_cmpuint(handed->len, ==, 1);
    g_assert_cmpstr(json_object_get_string_member(g_ptr_array_index(handed, 0), "id"), ==,
                    clawt_task_get_id(proxy));
    g_assert_cmpstr(json_object_get_string_member(g_ptr_array_index(handed, 0), "assignee"), ==,
                    "a-lead@alpha");
    line = clawt_fed_task_line(g_ptr_array_index(handed, 0));
    g_assert_nonnull(strstr(line, "Port the parser"));
    g_assert_nonnull(strstr(line, "a-lead@alpha"));
    g_assert_true(clawt_fed_agent_is_lead(fleet, agent_in(fleet, "a-lead")));
    g_assert_false(clawt_fed_agent_is_lead(fleet, agent_in(fleet, "a-long")));
    g_assert_cmpstr(clawt_fed_team_lead(fleet, "core"), ==, "a-lead");
    details = clawt_fed_agent_details(fleet, agent_in(fleet, "a-lead"));
    g_assert_nonnull(details);
    g_assert_nonnull(strstr(details, "Lead of Core"));
    g_assert_nonnull(strstr(details, "Model: opus-x"));
    g_assert_nonnull(strstr(details, "Writes the hard half."));

    /* A's view of B carries no details: nothing to show on hover. */
    {
        g_autoptr(JsonObject) on_a = wait_for_fleet(&p, p.ca, "bravo-lab", has_agent,
                                                    (gpointer)"b-lead", "b-lead on A");
        g_autofree gchar *none = clawt_fed_agent_details(on_a, agent_in(on_a, "b-lead"));

        g_assert_null(none);
        g_assert_false(clawt_fed_agent_is_lead(on_a, agent_in(on_a, "b-lead")));
    }

    /* Finished, it leaves the list. */
    g_assert_cmpuint(clawt_task_manager_cancel(p.b->tasks, clawt_task_get_id(proxy),
                                               "not needed", "operator"), >=, 1);
    gone = wait_for_fleet(&p, p.cb, "alpha", has_tasks, GUINT_TO_POINTER(0), "no handed task");

    pair_down(&p);
}

/*
 * Acceptance 4.  The build hook runs where the roster is built.  It waits
 * there for the main context's timer to fire BUILD_TICKS more times: on a
 * worker it does, and the build goes on; on the main thread the timer
 * cannot fire, and the hook gives up after a second and says so.
 *
 * The timer also stands still while the main thread is busy with
 * something else, and agent.set is: its reply waits for the fleet's
 * re-render, which for 500 agents took 6.5 seconds under ASan at a load
 * of 20 -- and the build it triggers ran on its worker inside that
 * window, so the gate counted a build that was off the loop as one that
 * stopped it.  A build whose window overlaps that request is excused
 * rather than judged, and at least one build must still be judged.
 * VENTURE #370 plans that re-render a slice at a time, so the overlap
 * now stalls the loop for a slice rather than seconds; the excuse stays
 * for a loaded machine, and longest_gap reports what the loop saw.
 */
#define BUILD_TICKS (10)

typedef struct {
    GThread *main_thread;
    gint64   last_tick;        /* main thread only */
    gint64   longest_gap;      /* main thread only */
    gint     ticks;            /* atomic */
    gint     builds;           /* atomic */
    gint     on_main;          /* atomic: builds that ran on the main thread */
    gint     starved;          /* atomic: builds during which the timer stood still */
    gint     main_busy;        /* atomic: the main thread is inside a request of its own */
    gint     excused;          /* atomic: builds that stalled while main_busy was set */
} BuildWatch;

static gboolean
watch_tick(
    gpointer user_data
){
    BuildWatch *w = user_data;
    gint64 now = g_get_monotonic_time();

    if (w->last_tick != 0 && now - w->last_tick > w->longest_gap)
        w->longest_gap = now - w->last_tick;
    w->last_tick = now;
    g_atomic_int_inc(&w->ticks);
    return G_SOURCE_CONTINUE;
}

static void
watch_build(
    gpointer user_data
){
    BuildWatch *w = user_data;
    gint start = g_atomic_int_get(&w->ticks);
    gint64 deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
    gboolean busy_at_start = g_atomic_int_get(&w->main_busy);

    g_atomic_int_inc(&w->builds);
    if (g_thread_self() == w->main_thread)
        g_atomic_int_inc(&w->on_main);
    while (g_atomic_int_get(&w->ticks) - start < BUILD_TICKS) {
        if (g_get_monotonic_time() > deadline) {
            if (busy_at_start || g_atomic_int_get(&w->main_busy))
                g_atomic_int_inc(&w->excused);
            else
                g_atomic_int_inc(&w->starved);
            return;
        }
        g_usleep(1000);
    }
}

static gboolean
has_many(
    JsonObject *fleet,
    gpointer    data
){
    JsonArray *agents = json_object_get_array_member(fleet, "agents");

    return agents != NULL && json_array_get_length(agents) == GPOINTER_TO_UINT(data)
        && agent_in(fleet, "a-many-000") != NULL
        && json_object_has_member(agent_in(fleet, "a-many-000"), "description");
}

static gboolean
many_000_changed(
    JsonObject *fleet,
    gpointer    data
){
    JsonObject *a = agent_in(fleet, "a-many-000");

    return a != NULL && g_strcmp0(json_object_get_string_member_with_default(a, "description", ""),
                                  data) == 0;
}

/*
 * clawt-test: serial /fed-roster/many-agents-keep-the-loop
 * Five hundred agents re-rendered inside the client's 20-second answer,
 * with a timer that must tick within a second throughout: under ASan
 * with the suite running beside it, agent.set took longer than the
 * client waits (VENTURE #426), so it runs alone after the parallel run.
 */
static void
test_many_agents_keep_the_loop(void)
{
    Pair p;
    BuildWatch watch;
    GSource *ticker;
    g_autoptr(JsonObject) fleet = NULL;
    g_autoptr(JsonObject) changed = NULL;
    g_autoptr(JsonObject) built = NULL;
    g_autoptr(GError) error = NULL;
    gint before;

    memset(&watch, 0, sizeof(watch));
    watch.main_thread = g_thread_self();
    memset(&p, 0, sizeof(p));
    pair_up(&p, TRUE);

    ticker = g_timeout_source_new(2);
    g_source_set_callback(ticker, watch_tick, &watch, NULL);
    g_source_attach(ticker, p.context);
    clawt_daemon_federation_set_roster_build_hook(watch_build, &watch);

    link_them(&p);
    fleet = wait_for_fleet(&p, p.cb, "alpha", has_many, GUINT_TO_POINTER(MANY_AGENTS),
                           "500 agents on B");

    /* A change on A: built again, off the main loop, and pushed. */
    before = g_atomic_int_get(&watch.builds);
    {
        gint64 asked;
        g_autoptr(JsonObject) r = NULL;

        watch.last_tick = 0;
        watch.longest_gap = 0;
        asked = g_get_monotonic_time();
        g_atomic_int_set(&watch.main_busy, 1);
        r = ask(p.ca, "agent.set",
            payload_of("{\"agent\":\"a-many-000\",\"key\":\"description\","
                       "\"value\":\"Changed while the loop ran.\"}"), &error);
        g_atomic_int_set(&watch.main_busy, 0);
        g_assert_no_error(error);
        /*
         * What the reply costs: it waits for the fleet's re-render.  The
         * loop does not: the fleet is planned a slice at a time (VENTURE
         * #370), so the longest the 2 ms timer waited is a slice, not the
         * whole fleet's planning (about 400 ms in a release build).
         */
        g_test_message("agent.set on %u agents answered in %" G_GINT64_FORMAT
                       " ms; the loop's longest gap %" G_GINT64_FORMAT " ms",
                       (guint)MANY_AGENTS,
                       (g_get_monotonic_time() - asked) / 1000,
                       watch.longest_gap / 1000);
    }
    changed = wait_for_fleet(&p, p.cb, "alpha", many_000_changed,
                             (gpointer)"Changed while the loop ran.", "the change on B");
    g_test_message("roster builds %d (%d after the change), on the main thread %d, "
                   "with the timer stopped %d (excused %d), ticks %d",
                   g_atomic_int_get(&watch.builds), g_atomic_int_get(&watch.builds) - before,
                   g_atomic_int_get(&watch.on_main), g_atomic_int_get(&watch.starved),
                   g_atomic_int_get(&watch.excused), g_atomic_int_get(&watch.ticks));
    clawt_daemon_federation_set_roster_build_hook(NULL, NULL);
    g_source_destroy(ticker);
    g_source_unref(ticker);

    g_assert_cmpint(g_atomic_int_get(&watch.builds) - before, >=, 1);
    g_assert_cmpint(g_atomic_int_get(&watch.on_main), ==, 0);
    g_assert_cmpint(g_atomic_int_get(&watch.starved), ==, 0);
    g_assert_cmpint(g_atomic_int_get(&watch.builds) - g_atomic_int_get(&watch.excused), >=, 1);

    /* The roster is the 500, capped there. */
    built = clawt_daemon_federation_build_roster(p.a, "bravo-lab");
    g_assert_nonnull(built);
    g_assert_cmpuint(json_array_get_length(json_object_get_array_member(built, "agents")), ==,
                     MANY_AGENTS);

    pair_down(&p);
}

int
main(int argc, char *argv[])
{
    /* A home of its own: a daemon reads ~/.agents/skills and more under $HOME. */
    clawt_test_init(&argc, &argv);
    g_test_add_func("/fed-roster/details-by-tier", test_details_by_tier);
    g_test_add_func("/fed-roster/sanitize-drops", test_sanitize_drops);
    g_test_add_func("/fed-roster/fleet-lead-and-tasks", test_fleet_lead_and_tasks);
    g_test_add_func("/fed-roster/many-agents-keep-the-loop", test_many_agents_keep_the_loop);
    return g_test_run();
}
