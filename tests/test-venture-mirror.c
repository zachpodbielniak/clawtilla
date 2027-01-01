/*
 * test-venture-mirror.c - Tasks copied into VENTURE tickets
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The mirror against a fake VENTURE: a request function that answers
 * from an idle callback, as the real transport answers from the loop,
 * and records every request -- which token, which body, which key.  No
 * socket anywhere.  The two failures that matter: a write made as the
 * wrong agent, and a change the outbox loses or sends twice.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

/* ── The fake VENTURE ────────────────────────────────────────────── */

typedef struct {
    gchar *method;
    gchar *url;
    gchar *token;
    gchar *key;
    gchar *body;
} Sent;

static void
sent_free(gpointer data)
{
    Sent *sent = data;

    g_free(sent->method);
    g_free(sent->url);
    g_free(sent->token);
    g_free(sent->key);
    g_free(sent->body);
    g_free(sent);
}

typedef struct {
    gchar          *dir;
    ClawtTaskStore *store;
    ClawtVentureMirror *mirror;
    GPtrArray      *sent;          /* Sent */
    gchar          *remote;        /* what every task's checkout says */
    gint64          next_ticket;
    gint64          next_comment;
    guint           create_conflicts;   /* answer this many POST ticket 409 */
    guint           patch_conflicts;    /* and this many PATCH 409 */
    const gchar    *lose_create;        /* the next POST here: no answer */
    guint           unavailable;        /* and this many anything 503 */
    guint           not_sent;           /* and this many never sent */

    /* the reverse direction: what VENTURE answers, and what was done */
    gchar          *changed;            /* GET ticket?external_ref__like */
    gchar          *comments;           /* GET ticket_comment?ticket_id__in */
    gchar          *assigned;           /* GET ticket?assignee=scout-bot */
    GPtrArray      *inbound;            /* "cancel <task>", ... */
    gchar          *party;              /* whose the last comment was */
    gboolean        budget_refuses;     /* POST runs/external answers 409 */
    gint64          create_org;         /* organization_id in a created ticket */
    gchar          *intake_url;         /* the url intake was handed */
    gchar          *intake_task;        /* and the task it made */
    gboolean        inferred;           /* the task's result was inferred */
    gboolean        name_intake;        /* intake names its task "#N title" */

    /*
     * Organizations.  VENTURE answers a list that names no organization_id
     * from the token's default organization only; these are what it
     * answers for organization_id=2, a second one the account is in.
     */
    gchar          *memberships;        /* whoami's, as JSON; NULL: none */
    gchar          *changed_2;
    gchar          *comments_2;
    gchar          *assigned_2;
    gint64          adopt_org;          /* adoption finds only with this id */
    guint           comment_conflicts;  /* answer this many POST comment 409 */

    /*
     * Teams.  Todo tickets with a team and nobody assigned, as VENTURE
     * lists them (team_id=N&assignee=, paged by id__gt), in the
     * default organization and the second; the team memberships, as
     * the fleet's users' are asked for; and each agent's standing, as the daemon would
     * answer it: its open tasks, and whether it leads a clawtilla team.
     */
    gchar          *team_tickets;
    gchar          *team_tickets_2;
    gchar          *team_members;
    GHashTable     *open_tasks;         /* agent -> GINT_TO_POINTER(n) */
    gchar          *leads;              /* the one agent that leads, or NULL */

    /*
     * VENTURE #30: what a PATCH of a ticket and a read of one answer, when
     * not the usual 200 -- a token minted before its user joined the
     * ticket's organization is answered 404 by both.
     */
    guint           patch_status;       /* every PATCH /ticket/N, or 0 */
    guint           read_status;        /* every GET /ticket/N, or 0 */
    gchar          *read_body;          /* and its body, or NULL */

    /*
     * One ticket kept as VENTURE keeps it: read as it stands, and a PATCH
     * with another version than its own is answered 409 and changes nothing.
     */
    JsonObject     *kept_ticket;
    guint           kept_ticket_conflicts;

    /* cancelled as intake is asked for a task, before the task is linked */
    ClawtTask      *cancel_at_intake;
} Fixture;

typedef struct {
    ClawtVentureMirrorReply reply;
    gpointer                data;
    guint                   status;
    gchar                  *body;
} Answer;

static gboolean
deliver(gpointer data)
{
    Answer *answer = data;

    answer->reply(answer->status, answer->body, answer->data);
    g_free(answer->body);
    g_free(answer);
    return G_SOURCE_REMOVE;
}

/*
 * A list as VENTURE answers it: the records of @rows (an array, or an
 * object with `records`) in the request's team_id, above its id__gt and
 * not in its id__not_in, the first ten.
 */
static gchar *
fake_page(const gchar *rows, const gchar *path)
{
    g_autoptr(JsonNode) node = json_from_string(rows, NULL);
    g_autoptr(JsonNode) out = json_node_new(JSON_NODE_ARRAY);
    JsonArray *page = json_array_new();
    JsonArray *all;
    const gchar *gt = strstr(path, "id__gt=");
    gint64 after = (gt != NULL) ? g_ascii_strtoll(gt + 7, NULL, 10) : 0;
    const gchar *in_team = strstr(path, "team_id=");
    gint64 team = (in_team != NULL) ? g_ascii_strtoll(in_team + 8, NULL, 10)
                                    : 0;
    const gchar *not_in = strstr(path, "id__not_in=");
    g_auto(GStrv) skip = NULL;
    guint i;

    if (not_in != NULL) {
        g_autofree gchar *list = g_strndup(not_in + 11,
                                           strcspn(not_in + 11, "&"));

        skip = g_strsplit(list, ",", -1);
    }

    g_assert_nonnull(node);
    all = JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node)
        : json_object_get_array_member(json_node_get_object(node), "records");

    for (i = 0; i < json_array_get_length(all) &&
                json_array_get_length(page) < 10; i++) {
        JsonObject *t = json_array_get_object_element(all, i);

        g_autofree gchar *id = g_strdup_printf("%" G_GINT64_FORMAT,
            json_object_get_int_member(t, "id"));

        if (json_object_get_int_member(t, "id") <= after ||
            (team > 0 && json_object_get_int_member_with_default(
                             t, "team_id", 0) != team) ||
            (skip != NULL && g_strv_contains((const gchar *const *)skip, id)))
            continue;

        json_array_add_element(page,
            json_node_copy(json_array_get_element(all, i)));
    }

    json_node_take_array(out, page);
    return json_to_string(out, FALSE);
}

/*
 * An assignee's ticket list, as VENTURE answers it (VENTURE #844):
 * `external_ref=` keeps the tickets with no reference (null, missing or
 * blank), `external_ref__like=P%` those whose reference starts with P,
 * `id__gt=N` those after N, and `limit` cuts the page.  Rows are given in
 * id order, which is the order intake asks for.
 */
static gchar *
fake_assigned(const gchar *rows, const gchar *path)
{
    g_autoptr(JsonNode) node = json_from_string(rows, NULL);
    g_autoptr(JsonNode) out = json_node_new(JSON_NODE_ARRAY);
    JsonArray *page = json_array_new();
    JsonArray *all;
    const gchar *gt = strstr(path, "id__gt=");
    gint64 after = (gt != NULL) ? g_ascii_strtoll(gt + 7, NULL, 10) : 0;
    const gchar *lim = strstr(path, "limit=");
    guint limit = (lim != NULL) ? (guint)g_ascii_strtoull(lim + 6, NULL, 10)
                                : 0;
    gboolean none = strstr(path, "&external_ref=&") != NULL;
    const gchar *like = strstr(path, "external_ref__like=");
    g_autofree gchar *prefix = NULL;
    guint i;

    if (like != NULL) {
        g_autofree gchar *raw = g_strndup(like + 19, strcspn(like + 19, "&"));

        prefix = g_uri_unescape_string(raw, NULL);
        g_assert_nonnull(prefix);
        g_assert_true(g_str_has_suffix(prefix, "%"));
        prefix[strlen(prefix) - 1] = '\0';
    }

    g_assert_nonnull(node);
    all = JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node)
        : json_object_get_array_member(json_node_get_object(node), "records");

    for (i = 0; i < json_array_get_length(all) &&
                (limit == 0 || json_array_get_length(page) < limit); i++) {
        JsonObject *t = json_array_get_object_element(all, i);
        const gchar *ext = NULL;

        if (json_object_has_member(t, "external_ref") &&
            !json_object_get_null_member(t, "external_ref"))
            ext = json_object_get_string_member(t, "external_ref");

        if (json_object_get_int_member(t, "id") <= after ||
            (none && ext != NULL && *ext != '\0') ||
            (prefix != NULL && (ext == NULL || !g_str_has_prefix(ext, prefix))))
            continue;

        json_array_add_element(page,
            json_node_copy(json_array_get_element(all, i)));
    }

    json_node_take_array(out, page);
    return json_to_string(out, FALSE);
}

static void
kept_ticket_set(Fixture *fixture, const gchar *field, const gchar *value)
{
    JsonObject *ticket = fixture->kept_ticket;

    json_object_set_string_member(ticket, field, value);
    json_object_set_int_member(ticket, "version",
        json_object_get_int_member(ticket, "version") + 1);
}

static gchar *
kept_ticket_text(Fixture *fixture)
{
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);

    json_node_set_object(node, fixture->kept_ticket);
    return json_to_string(node, FALSE);
}

static gboolean
kept_ticket_is_at(Fixture *fixture, const gchar *path)
{
    g_autofree gchar *at = NULL;

    if (fixture->kept_ticket == NULL)
        return FALSE;

    at = g_strdup_printf("/api/v1/ticket/%" G_GINT64_FORMAT,
                         json_object_get_int_member(fixture->kept_ticket,
                                                    "id"));
    return g_strcmp0(path, at) == 0;
}

static guint
kept_ticket_patch(Fixture *fixture, const gchar *body)
{
    g_autoptr(JsonNode) node = json_from_string(body, NULL);
    JsonObject *ticket = fixture->kept_ticket;
    gint64 version = json_object_get_int_member(ticket, "version");
    g_autoptr(GList) fields = NULL;
    JsonObject *patch;
    GList *l;

    g_assert_nonnull(node);
    patch = json_node_get_object(node);

    if (json_object_get_int_member(patch, "version") != version) {
        fixture->kept_ticket_conflicts++;
        return 409;
    }

    fields = json_object_get_members(patch);
    for (l = fields; l != NULL; l = l->next)
        json_object_set_member(ticket, l->data,
            json_node_copy(json_object_get_member(patch, l->data)));

    json_object_set_int_member(ticket, "version", version + 1);
    return 200;
}

static void
fake_send(ClawtVentureMirror     *mirror,
          const gchar            *method,
          const gchar            *url,
          const gchar            *token,
          const gchar            *key,
          const gchar            *body,
          ClawtVentureMirrorReply reply,
          gpointer                reply_data,
          gpointer                user_data)
{
    Fixture *fixture = user_data;
    Sent *sent = g_new0(Sent, 1);
    Answer *answer = g_new0(Answer, 1);
    const gchar *path = url + strlen("http://v.test");
    /* organization_id=2 is the second organization; none is the default */
    gboolean in_second = (strstr(path, "organization_id=2") != NULL);
    g_autofree gchar *adopt_scope = g_strdup_printf(
        "organization_id=%" G_GINT64_FORMAT, fixture->adopt_org);
    gboolean adoptable = (fixture->adopt_org == 0 ||
                          strstr(path, adopt_scope) != NULL);

    (void)mirror;

    sent->method = g_strdup(method);
    sent->url = g_strdup(path);
    sent->token = g_strdup(token);
    sent->key = g_strdup(key);
    sent->body = g_strdup(body);
    g_ptr_array_add(fixture->sent, sent);

    answer->reply = reply;
    answer->data = reply_data;
    answer->status = 200;

    if (fixture->not_sent > 0) {
        fixture->not_sent--;
        answer->status = CLAWT_VENTURE_MIRROR_STATUS_NOT_SENT;
        answer->body = g_strdup("{\"message\":\"not a URL clawtilla can "
                                "dial\"}");
    } else if (fixture->lose_create != NULL &&
               g_strcmp0(method, "POST") == 0 &&
               g_strcmp0(path, fixture->lose_create) == 0) {
        fixture->lose_create = NULL;
        answer->status = 0;
    } else if (fixture->unavailable > 0) {
        fixture->unavailable--;
        answer->status = 503;
    } else if (g_str_has_prefix(path, "/api/v1/whoami")) {
        if (g_strcmp0(token, "t-bad") == 0) {
            answer->status = 401;
        } else {
            /* t-lead is user 11, t-scout 12, t-helper 13 */
            gint64 user_id = g_strcmp0(token, "t-lead") == 0 ? 11
                : g_strcmp0(token, "t-scout") == 0 ? 12
                : g_strcmp0(token, "t-helper") == 0 ? 13 : 90;

            answer->body = g_strdup_printf(
                "{\"actor\":\"API token #%s\",\"user\":{\"id\":%"
                G_GINT64_FORMAT ",\"username\":\"%s-bot\"}"
                "%s%s}", token, user_id, token + 2,
                fixture->memberships != NULL ? ",\"memberships\":" : "",
                fixture->memberships != NULL ? fixture->memberships : "");
        }
    } else if (g_str_has_prefix(path, "/api/v1/forge_repo/resolve")) {
        if (strstr(path, "known") != NULL)
            answer->body = g_strdup("{\"id\":7,\"organization_id\":3}");
        else
            answer->status = 404;
    } else if (g_strcmp0(method, "POST") == 0 &&
               g_strcmp0(path, "/api/v1/ticket") == 0 &&
               g_strcmp0(token, "t-viewer") == 0) {
        answer->status = 202;
        answer->body = g_strdup("{\"staged\":true}");
    } else if (g_strcmp0(method, "POST") == 0 &&
               g_strcmp0(path, "/api/v1/ticket") == 0) {
        if (fixture->create_conflicts > 0) {
            fixture->create_conflicts--;
            answer->status = 409;
        } else {
            answer->status = 201;
            answer->body = g_strdup_printf(
                "{\"id\":%" G_GINT64_FORMAT ",\"version\":1,"
                "\"issue_type\":\"task\",\"organization_id\":%"
                G_GINT64_FORMAT "}", ++fixture->next_ticket,
                fixture->create_org);
        }
    } else if (g_strcmp0(path, "/api/v1/activity/ticket/30") == 0) {
        answer->body = g_strdup(
            "[{\"kind\":\"change\",\"action\":\"update\","
            "\"actor\":\"API token #t-lead\",\"changes\":{\"assignee\":"
            "{\"from\":null,\"to\":\"scout-bot\"}}},"
            " {\"kind\":\"change\",\"action\":\"create\","
            "\"actor\":\"alice\",\"changes\":null}]");
    } else if (g_strcmp0(path, "/api/v1/activity/ticket/51") == 0) {
        /* a person made it; scout's own account put it in the team */
        answer->body = g_strdup(
            "[{\"kind\":\"change\",\"action\":\"update\","
            "\"actor\":\"API token #t-scout\",\"changes\":{\"team_id\":"
            "{\"from\":null,\"to\":7}}},"
            " {\"kind\":\"change\",\"action\":\"create\","
            "\"actor\":\"alice\",\"changes\":null}]");
    } else if (g_str_has_prefix(path, "/api/v1/activity/ticket/")) {
        answer->body = g_strdup(
            "[{\"kind\":\"change\",\"action\":\"create\","
            "\"actor\":\"alice\",\"changes\":null}]");
    } else if (g_strcmp0(path, "/api/v1/ticket_link") == 0) {
        answer->status = 201;
        answer->body = g_strdup("{\"id\":90}");
    } else if (g_strcmp0(path, "/api/v1/milestone/5") == 0) {
        answer->body = g_strdup("{\"id\":5,\"name\":\"Beta\","
                                "\"due_on\":\"2026-12-01\",\"status\":\"open\"}");
    } else if (g_strcmp0(path, "/api/v1/goal/6") == 0) {
        answer->body = g_strdup("{\"id\":6,\"name\":\"Ship titles\","
                                "\"current_value\":4,\"target_value\":12,"
                                "\"unit\":\"titles\"}");
    } else if (g_strcmp0(path, "/api/v1/runs/external") == 0) {
        if (fixture->budget_refuses) {
            answer->status = 409;
            answer->body = g_strdup("{\"message\":\"budget Fleet is spent\"}");
        } else {
            answer->status = 201;
            answer->body = g_strdup("{\"id\":70}");
        }
    } else if (g_str_has_prefix(path, "/api/v1/runs/external/")) {
        answer->body = g_strdup("{\"id\":70}");
    } else if (g_str_has_prefix(path, "/api/v1/ticket?external_ref__like=")) {
        const gchar *rows = in_second ? fixture->changed_2 : fixture->changed;

        answer->body = g_strdup(rows != NULL ? rows : "[]");
    } else if (g_str_has_prefix(path, "/api/v1/ticket_comment?created_at__lt=")) {
        answer->body = g_strdup("{\"items\":[{\"id\":5}]}");
    } else if (g_str_has_prefix(path, "/api/v1/ticket_comment?ticket_id__in=")) {
        const gchar *rows = in_second ? fixture->comments_2 : fixture->comments;

        answer->body = g_strdup(rows != NULL ? rows : "[]");
    } else if (g_str_has_prefix(path, "/api/v1/ticket?team_id=")) {
        const gchar *rows = in_second ? fixture->team_tickets_2
                                      : fixture->team_tickets;

        answer->body = fake_page(rows != NULL ? rows : "[]", path);
    } else if (g_str_has_prefix(path, "/api/v1/team_membership?user_id__in=")) {
        answer->body = g_strdup(fixture->team_members != NULL
                                ? fixture->team_members : "[]");
    } else if (g_str_has_prefix(path, "/api/v1/ticket?assignee=")) {
        const gchar *rows = in_second ? fixture->assigned_2 : fixture->assigned;

        answer->body = (strstr(path, "assignee=scout-bot") != NULL &&
                        rows != NULL) ? fake_assigned(rows, path)
                                      : g_strdup("[]");
    } else if (g_strcmp0(method, "GET") == 0 &&
               g_str_has_prefix(path, "/api/v1/ticket?external_ref=")) {
        answer->body = g_strdup(adoptable
            ? "{\"items\":[{\"id\":42,\"version\":5,\"issue_type\":\"task\"}]}"
            : "{\"items\":[]}");
    } else if (g_strcmp0(method, "GET") == 0 &&
               g_str_has_prefix(path, "/api/v1/ticket_comment?external_ref=")) {
        answer->body = g_strdup(adoptable ? "{\"items\":[{\"id\":77}]}"
                                          : "{\"items\":[]}");
    } else if (g_strcmp0(method, "PATCH") == 0 &&
               g_str_has_prefix(path, "/api/v1/ticket/") &&
               fixture->patch_status != 0) {
        answer->status = fixture->patch_status;
        answer->body = g_strdup(fixture->patch_status == 404
            ? "{\"message\":\"No such record: 1\"}"
            : "{\"message\":\"Forbidden: requires the editor role\"}");
    } else if (kept_ticket_is_at(fixture, path)) {
        if (g_strcmp0(method, "PATCH") == 0)
            answer->status = kept_ticket_patch(fixture, body);
        if (answer->status == 200)
            answer->body = kept_ticket_text(fixture);
    } else if (g_strcmp0(method, "GET") == 0 &&
               g_str_has_prefix(path, "/api/v1/ticket/") &&
               (fixture->read_status != 0 || fixture->read_body != NULL)) {
        answer->status = fixture->read_status != 0 ? fixture->read_status
                                                   : 200;
        answer->body = g_strdup(fixture->read_body);
    } else if (g_strcmp0(method, "PATCH") == 0) {
        if (fixture->patch_conflicts > 0) {
            fixture->patch_conflicts--;
            answer->status = 409;
        } else {
            answer->body = g_strdup("{\"version\":9}");
        }
    } else if (g_strcmp0(method, "GET") == 0 &&
               g_str_has_prefix(path, "/api/v1/ticket/")) {
        answer->body = g_strdup("{\"version\":8}");
    } else if (g_strcmp0(path, "/api/v1/ticket_comment") == 0 &&
               fixture->comment_conflicts > 0) {
        fixture->comment_conflicts--;
        answer->status = 409;
    } else if (g_strcmp0(path, "/api/v1/ticket_comment") == 0) {
        answer->status = 201;
        answer->body = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT "}",
                                       ++fixture->next_comment);
    } else {
        answer->status = 404;
    }

    g_idle_add(deliver, answer);
}

static GStrv
fake_target(ClawtVentureMirror *mirror, const gchar *task_id,
            ClawtTask *task, gint64 *repo_id, gpointer user_data)
{
    Fixture *fixture = user_data;
    const gchar *one[] = { fixture->remote, NULL };

    (void)mirror;
    (void)task;
    (void)task_id;
    *repo_id = 0;

    return (fixture->remote != NULL) ? g_strdupv((GStrv)one) : NULL;
}

static void
fixture_setup(Fixture *fixture, gconstpointer data)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;

    (void)data;

    fixture->dir = g_dir_make_tmp("clawt-mirror-XXXXXX", NULL);
    path = g_build_filename(fixture->dir, "tasks.db", NULL);
    fixture->store = clawt_task_store_new(path, &error);
    g_assert_no_error(error);
    clawt_task_store_set_mirror(fixture->store, TRUE);

    fixture->sent = g_ptr_array_new_with_free_func(sent_free);
    fixture->inbound = g_ptr_array_new_with_free_func(g_free);
    fixture->remote = g_strdup("git@forge.test:acme/known.git");
    fixture->open_tasks = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);

    fixture->mirror = clawt_venture_mirror_new(fixture->store, NULL);
    clawt_venture_mirror_set_request_func(fixture->mirror, fake_send,
                                          fixture, NULL);
    clawt_venture_mirror_set_target_func(fixture->mirror, fake_target,
                                         fixture, NULL);
    clawt_venture_mirror_set_account(fixture->mirror, "lead", "books-lead",
                                     "http://v.test", "t-lead");
    clawt_venture_mirror_set_account(fixture->mirror, "scout", "books-scout",
                                     "http://v.test", "t-scout");
}

static void
fixture_teardown(Fixture *fixture, gconstpointer data)
{
    (void)data;

    g_clear_object(&fixture->mirror);
    g_clear_object(&fixture->store);
    g_ptr_array_unref(fixture->sent);
    g_ptr_array_unref(fixture->inbound);
    g_free(fixture->party);
    g_free(fixture->remote);
    g_free(fixture->changed);
    g_free(fixture->comments);
    g_free(fixture->assigned);
    g_free(fixture->memberships);
    g_free(fixture->changed_2);
    g_free(fixture->comments_2);
    g_free(fixture->assigned_2);
    g_free(fixture->intake_url);
    g_free(fixture->intake_task);
    g_free(fixture->team_tickets);
    g_free(fixture->team_tickets_2);
    g_free(fixture->team_members);
    g_clear_pointer(&fixture->open_tasks, g_hash_table_unref);
    g_free(fixture->leads);
    g_free(fixture->read_body);
    g_clear_pointer(&fixture->kept_ticket, json_object_unref);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
}

static gboolean
on_drain_deadline(gpointer data)
{
    gboolean *expired = data;

    *expired = TRUE;
    return G_SOURCE_REMOVE;
}

/*
 * Drains until the mirror has nothing in flight and nothing due.
 *
 * Whatever is ready runs first, then the loop blocks for the next event
 * while a job is in flight: a job that ends kicks the mirror for the next
 * row, so idle with nothing in flight is only true once that kick has run.
 * The deadline fails a mirror that never settles; it is not a wait.
 */
static void
drain(Fixture *fixture)
{
    g_autoptr(GSource) deadline = g_timeout_source_new_seconds(30);
    gboolean expired = FALSE;

    clawt_venture_mirror_kick(fixture->mirror);
    g_source_set_callback(deadline, on_drain_deadline, &expired, NULL);
    g_source_attach(deadline, NULL);

    for (;;) {
        while (g_main_context_iteration(NULL, FALSE))
            ;
        if (!clawt_venture_mirror_is_busy(fixture->mirror) || expired)
            break;
        g_main_context_iteration(NULL, TRUE);
    }
    g_source_destroy(deadline);

    g_assert_false(clawt_venture_mirror_is_busy(fixture->mirror));
}

static ClawtTask *
save_task(Fixture *fixture, const gchar *origin, const gchar *assignee,
          ClawtTaskState state)
{
    ClawtTask *task = clawt_task_new(origin, assignee, "Fix the header\n\n"
                                     "It wraps on narrow screens.");
    g_autoptr(GError) error = NULL;

    clawt_task_set_title(task, "Fix the header");
    clawt_task_set_state(task, state);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, &error));
    g_assert_no_error(error);

    return task;
}

static Sent *
find_sent(Fixture *fixture, const gchar *method, const gchar *prefix)
{
    guint i;

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_strcmp0(sent->method, method) == 0 &&
            g_str_has_prefix(sent->url, prefix))
            return sent;
    }

    return NULL;
}

static guint
count_sent(Fixture *fixture, const gchar *method, const gchar *prefix)
{
    guint i;
    guint n = 0;

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_strcmp0(sent->method, method) == 0 &&
            g_str_has_prefix(sent->url, prefix))
            n++;
    }

    return n;
}

static JsonObject *
body_of(Sent *sent, JsonNode **holder)
{
    *holder = json_from_string(sent->body, NULL);
    g_assert_nonnull(*holder);
    return json_node_get_object(*holder);
}

/* ── Tests ───────────────────────────────────────────────────────── */

/* Counts ::account-learned, keeping the last agent and username. */
typedef struct {
    guint  count;
    gchar *agent;
    gchar *user;
} Learned;

static void
on_learned(ClawtVentureMirror *mirror, const gchar *agent_id,
           const gchar *username, gpointer data)
{
    Learned *learned = data;

    (void)mirror;
    learned->count++;
    g_free(learned->agent);
    g_free(learned->user);
    learned->agent = g_strdup(agent_id);
    learned->user = g_strdup(username);
}

/*
 * Each account's username is announced once, when whoami first answers:
 * the daemon tells the agent who it is in VENTURE from this, and a
 * signal on every pass would rewrite its TOOLS.org for nothing.
 */
static void
test_account_learned_once(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(ClawtTask) again = NULL;
    Learned learned = { 0 };
    gulong handler;

    (void)data;
    handler = g_signal_connect(fixture->mirror, "account-learned",
                               G_CALLBACK(on_learned), &learned);

    task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);
    g_assert_cmpuint(learned.count, ==, 2);
    g_assert_nonnull(learned.agent);
    g_assert_true(g_str_has_suffix(learned.user, "-bot"));

    /* another task, the same accounts: nothing new to say */
    again = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);
    g_assert_cmpuint(learned.count, ==, 2);

    g_signal_handler_disconnect(fixture->mirror, handler);
    g_free(learned.agent);
    g_free(learned.user);
}


/*
 * A task saved just before the mirror reads its outbox is in that read.
 *
 * The save is stamped due when it runs on the store's thread, which is
 * after it was queued; a delay that pushes it past a second boundary
 * makes the race certain rather than one run in fifty.
 */
static void
test_a_row_saved_before_the_read_is_due(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;

    (void)data;
    clawt_task_store_set_delay_for_testing(fixture->store, 1100);
    task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);
    clawt_task_store_set_delay_for_testing(fixture->store, 0);

    g_assert_nonnull(find_sent(fixture, "POST", "/api/v1/ticket"));
}

/*
 * The delegator files the ticket as its own account, assigned to the
 * assignee's VENTURE username; the assignee's account then writes only
 * what changed.
 *
 * What breaks if this regresses: VENTURE's activity log names the wrong
 * agent for the work, or a status change rewrites every field a person
 * may have edited.
 */
static void
test_files_then_updates_as_each_agent(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_PENDING);
    g_autoptr(ClawtVentureRef) ref = NULL;
    g_autoptr(JsonNode) create = NULL;
    g_autoptr(JsonNode) patch = NULL;
    g_autofree gchar *expected_ref = NULL;
    Sent *sent;
    JsonObject *o;

    (void)data;
    drain(fixture);

    /* each account asked who it is, once */
    g_assert_cmpuint(count_sent(fixture, "GET", "/api/v1/whoami"), ==, 2);
    g_assert_cmpstr(clawt_venture_mirror_account_user(fixture->mirror,
                                                      "scout"), ==, "scout-bot");

    sent = find_sent(fixture, "POST", "/api/v1/ticket");
    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-lead");
    {
        g_autofree gchar *key = g_strconcat("clawtilla-task-",
                                            clawt_task_get_id(task), NULL);

        g_assert_cmpstr(sent->key, ==, key);
    }
    o = body_of(sent, &create);
    expected_ref = g_strdup_printf("clawtilla:%s:%s", g_get_host_name(),
                                   clawt_task_get_id(task));
    g_assert_cmpstr(json_object_get_string_member(o, "assignee"), ==,
                    "scout-bot");
    g_assert_cmpstr(json_object_get_string_member(o, "status"), ==, "todo");
    g_assert_cmpstr(json_object_get_string_member(o, "kind"), ==, "internal");
    g_assert_cmpstr(json_object_get_string_member(o, "external_ref"), ==,
                    expected_ref);
    g_assert_cmpint(json_object_get_int_member(o, "repo_id"), ==, 7);
    g_assert_cmpint(json_object_get_int_member(o, "organization_id"), ==, 3);

    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(task));
    g_assert_cmpstr(ref->state, ==, "synced");
    g_assert_cmpint(ref->ticket_id, ==, 1);
    /* the repository's organization (3) is what the link switches to */
    g_assert_cmpint(ref->organization_id, ==, 3);
    g_assert_cmpstr(ref->url, ==,
                    "http://v.test/entity/3?back=%2Fe%2Fticket%2F1");

    /* running: one PATCH, by the assignee, with only the status */
    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    sent = find_sent(fixture, "PATCH", "/api/v1/ticket/1");
    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-scout");
    o = body_of(sent, &patch);
    g_assert_cmpstr(json_object_get_string_member(o, "status"), ==,
                    "in_progress");
    g_assert_cmpint(json_object_get_int_member(o, "version"), ==, 1);
    g_assert_false(json_object_has_member(o, "title"));
    g_assert_false(json_object_has_member(o, "assignee"));

    /* saved again unchanged: nothing sent */
    {
        guint before = fixture->sent->len;

        g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
        drain(fixture);
        g_assert_cmpuint(fixture->sent->len, ==, before);
    }
}

/*
 * No repository VENTURE knows: no ticket, and the reason kept -- and the
 * task's notes are dropped rather than chased.
 */
static void
test_unmatched_is_skipped(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(JsonNode) described = NULL;

    (void)data;
    g_free(fixture->remote);
    fixture->remote = g_strdup("https://elsewhere.test/acme/other.git");

    task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);

    g_assert_null(find_sent(fixture, "POST", "/api/v1/ticket"));
    described = clawt_venture_mirror_describe(fixture->store,
                                              clawt_task_get_id(task), NULL);
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(described), "state"), ==, "skipped");
    g_assert_nonnull(strstr(json_object_get_string_member(
        json_node_get_object(described), "reason"), "no repository"));

    g_assert_cmpint(clawt_task_store_add_note(fixture->store,
        clawt_task_get_id(task), "scout", "result", "done", NULL), >, 0);
    drain(fixture);
    g_assert_null(find_sent(fixture, "POST", "/api/v1/ticket_comment"));
}

/* Nobody involved has an account: nothing is sent at all. */
static void
test_no_account_sends_nothing(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "user", "nobody",
                                          CLAWT_TASK_PENDING);
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    drain(fixture);

    g_assert_cmpuint(fixture->sent->len, ==, 0);
    ref = clawt_task_store_venture_ref(fixture->store, clawt_task_get_id(task));
    g_assert_cmpstr(ref->state, ==, "skipped");
}

/*
 * A refused token is dead at once, named, and kept for the operator's
 * Retry -- which queues it again.
 */
static void
test_refused_token_is_dead_until_retried(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(JsonNode) described = NULL;
    const gchar *reason;
    guint queued = 0;

    (void)data;
    clawt_venture_mirror_set_account(fixture->mirror, "lead", "books-lead",
                                     "http://v.test", "t-bad");

    task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*refused lead's token*");
    drain(fixture);
    g_test_assert_expected_messages();

    described = clawt_venture_mirror_describe(fixture->store,
                                              clawt_task_get_id(task), NULL);
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(described), "state"), ==, "dead");
    reason = json_object_get_string_member(json_node_get_object(described),
                                           "reason");
    g_assert_nonnull(strstr(reason, "clawtilla connector connect books-lead"));

    g_assert_cmpuint(clawt_task_store_outbox_revive(fixture->store,
        clawt_task_get_id(task)), ==, 1);
    clawt_task_store_outbox_state(fixture->store, clawt_task_get_id(task),
                                  &queued, NULL, NULL);
    g_assert_cmpuint(queued, ==, 1);
}

/*
 * A create that timed out and landed is found by its reference, not
 * filed twice; then brought up to date.
 */
static void
test_conflict_adopts_the_ticket(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    fixture->create_conflicts = 1;

    task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==, 1);
    g_assert_nonnull(find_sent(fixture, "GET",
                               "/api/v1/ticket?external_ref=clawtilla"));
    g_assert_nonnull(find_sent(fixture, "PATCH", "/api/v1/ticket/42"));

    ref = clawt_task_store_venture_ref(fixture->store, clawt_task_get_id(task));
    g_assert_cmpint(ref->ticket_id, ==, 42);
    g_assert_cmpint(ref->version, ==, 9);
}

/* A stale version is re-read and the same change sent again. */
static void
test_stale_version_is_reread(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_PENDING);
    g_autoptr(JsonNode) second = NULL;
    guint i;
    Sent *last = NULL;

    (void)data;
    drain(fixture);

    fixture->patch_conflicts = 1;
    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket/1"), ==, 2);
    g_assert_nonnull(find_sent(fixture, "GET", "/api/v1/ticket/1"));

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_strcmp0(sent->method, "PATCH") == 0)
            last = sent;
    }

    g_assert_cmpint(json_object_get_int_member(body_of(last, &second),
                                               "version"), ==, 8);
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(second), "status"), ==, "done");
}

/* Names @ticket for @task, as `ticket` on clawtilla_delegate does. */
static void
bind_named_ticket(Fixture *fixture, ClawtTask *task, gint64 ticket)
{
    ClawtVentureRef ref = { 0 };

    ref.task_id = (gchar *)clawt_task_get_id(task);
    ref.ticket_id = ticket;
    ref.state = (gchar *)CLAWT_VENTURE_REF_BIND;
    g_assert_true(clawt_task_store_put_venture_ref(fixture->store, &ref,
                                                   NULL));
}

/*
 * A task delegated to do an existing ticket's work takes that ticket
 * over -- reads it, then writes its reference, status and assignee onto
 * it -- and files nothing (VENTURE #609).  The ticket's title is its
 * author's and is never written.
 */
static void
test_named_ticket_is_taken_over(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autoptr(ClawtVentureRef) ref = NULL;
    g_autoptr(JsonNode) holder = NULL;
    g_autofree gchar *ours = NULL;
    JsonObject *patch;
    Sent *sent;

    (void)data;
    bind_named_ticket(fixture, task, 1691);
    fixture->read_body = g_strdup(
        "{\"id\":1691,\"version\":4,\"title\":\"Port the parser\","
        "\"status\":\"todo\",\"assignee\":\"scout-bot\","
        "\"external_ref\":\"\",\"organization_id\":2}");
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==, 0);
    g_assert_nonnull(find_sent(fixture, "GET", "/api/v1/ticket/1691"));
    sent = find_sent(fixture, "PATCH", "/api/v1/ticket/1691");
    g_assert_nonnull(sent);

    patch = body_of(sent, &holder);
    ours = g_strdup_printf("clawtilla:%s:%s", g_get_host_name(),
                           clawt_task_get_id(task));
    g_assert_cmpstr(json_object_get_string_member(patch, "external_ref"), ==,
                    ours);
    g_assert_cmpstr(json_object_get_string_member(patch, "status"), ==,
                    "in_progress");
    g_assert_cmpint(json_object_get_int_member(patch, "version"), ==, 4);
    g_assert_false(json_object_has_member(patch, "title"));

    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(task));
    g_assert_cmpstr(ref->state, ==, "synced");
    g_assert_cmpint(ref->ticket_id, ==, 1691);
    g_assert_cmpint(ref->organization_id, ==, 2);
}

/*
 * A named ticket that is another's (it carries a reference already) is
 * not taken over, and nothing is filed in its place -- not on this
 * save, nor on the next, which is what a plain skip would have done.
 */
static void
test_named_ticket_of_another_files_nothing(Fixture *fixture,
                                           gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    bind_named_ticket(fixture, task, 1691);
    fixture->read_body = g_strdup(
        "{\"id\":1691,\"version\":4,\"title\":\"Port the parser\","
        "\"status\":\"todo\",\"external_ref\":\"jira:ABC-1\"}");
    drain(fixture);

    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==, 0);
    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket/"), ==, 0);

    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(task));
    g_assert_cmpstr(ref->state, ==, CLAWT_VENTURE_REF_UNBOUND);
    g_assert_nonnull(strstr(ref->reason, "jira:ABC-1"));
}

/*
 * Cancelled before its ticket was read -- a delegation refused after
 * the task was made -- the person's ticket is left alone rather than
 * given `cancelled`.
 */
static void
test_named_ticket_of_a_cancelled_task_is_left(Fixture *fixture,
                                              gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_CANCELLED);

    (void)data;
    bind_named_ticket(fixture, task, 1691);
    fixture->read_body = g_strdup(
        "{\"id\":1691,\"version\":4,\"title\":\"Port the parser\","
        "\"status\":\"todo\",\"external_ref\":\"\"}");
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==, 0);
    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket/"), ==, 0);
}

/* The status member of the last PATCH to @path, or NULL for none. */
static gchar *
last_patched_status(Fixture *fixture, const gchar *path)
{
    g_autoptr(JsonNode) holder = NULL;
    JsonObject *body;
    Sent *last = NULL;
    guint i;

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_strcmp0(sent->method, "PATCH") == 0 &&
            g_str_has_suffix(sent->url, path))
            last = sent;
    }

    if (last == NULL)
        return NULL;

    body = body_of(last, &holder);

    return g_strdup(json_object_get_string_member_with_default(body,
                                                               "status",
                                                               NULL));
}

/*
 * A ticket handed out twice.  The first task took ticket 1691 over and is
 * now @first_state, which the ticket says beside its reference; the
 * second, running, names the same ticket.  Only what the second one sends is left in
 * fixture->sent.  Returns the second task; *@first_reference is the first
 * one's.
 */
static ClawtTask *
hand_the_ticket_out_again(Fixture *fixture, ClawtTaskState first_state,
                          gchar **first_reference)
{
    g_autoptr(ClawtTask) first = save_task(fixture, "lead", "scout",
                                           CLAWT_TASK_RUNNING);
    ClawtTask *second;
    g_autofree gchar *left_as = NULL;

    bind_named_ticket(fixture, first, 1691);
    fixture->read_body = g_strdup(
        "{\"id\":1691,\"version\":4,\"title\":\"Port the parser\","
        "\"status\":\"todo\",\"external_ref\":\"\"}");
    drain(fixture);

    clawt_task_set_state(first, first_state);
    g_assert_true(clawt_task_store_save(fixture->store, first, NULL, NULL));
    drain(fixture);

    left_as = last_patched_status(fixture, "/api/v1/ticket/1691");
    g_assert_cmpstr(left_as, ==,
                    clawt_venture_mirror_ticket_status(first_state));

    *first_reference = g_strdup_printf("clawtilla:%s:%s", g_get_host_name(),
                                       clawt_task_get_id(first));
    g_free(fixture->read_body);
    fixture->read_body = g_strdup_printf(
        "{\"id\":1691,\"version\":9,\"title\":\"Port the parser\","
        "\"status\":\"%s\",\"assignee\":\"scout-bot\","
        "\"external_ref\":\"%s\"}", left_as, *first_reference);
    g_ptr_array_set_size(fixture->sent, 0);

    second = save_task(fixture, "lead", "scout", CLAWT_TASK_RUNNING);
    bind_named_ticket(fixture, second, 1691);
    drain(fixture);

    return second;
}

/*
 * A ticket whose task has ended is free for the next one, as it is for
 * intake: the reference the ended task left there is this host's own, and
 * the second task writes its own over it.  Otherwise the ticket goes on
 * saying `cancelled` or `done` while its work runs.
 */
static void
assert_the_second_task_takes_over(Fixture *fixture, ClawtTaskState first_state)
{
    g_autofree gchar *first_reference = NULL;
    g_autofree gchar *second_reference = NULL;
    g_autoptr(ClawtTask) second = hand_the_ticket_out_again(
        fixture, first_state, &first_reference);
    g_autoptr(JsonNode) holder = NULL;
    JsonObject *patch;
    Sent *takeover;

    g_assert_nonnull(find_sent(fixture, "GET", "/api/v1/ticket/1691"));
    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==, 0);
    takeover = find_sent(fixture, "PATCH", "/api/v1/ticket/1691");
    g_assert_nonnull(takeover);

    patch = body_of(takeover, &holder);
    second_reference = g_strdup_printf("clawtilla:%s:%s", g_get_host_name(),
                                       clawt_task_get_id(second));
    g_assert_cmpstr(json_object_get_string_member(patch, "external_ref"), ==,
                    second_reference);
    g_assert_cmpstr(json_object_get_string_member(patch, "status"), ==,
                    "in_progress");
}

static void
test_named_ticket_of_a_task_that_was_cancelled(Fixture *fixture,
                                               gconstpointer data)
{
    (void)data;
    assert_the_second_task_takes_over(fixture, CLAWT_TASK_CANCELLED);
}

static void
test_named_ticket_of_a_task_that_completed(Fixture *fixture,
                                           gconstpointer data)
{
    (void)data;
    assert_the_second_task_takes_over(fixture, CLAWT_TASK_COMPLETED);
}

/* While the first task is open the ticket stays that task's. */
static void
test_named_ticket_of_an_open_task_is_left(Fixture *fixture,
                                          gconstpointer data)
{
    g_autofree gchar *first_reference = NULL;
    g_autoptr(ClawtTask) second = hand_the_ticket_out_again(
        fixture, CLAWT_TASK_RUNNING, &first_reference);
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    g_assert_nonnull(find_sent(fixture, "GET", "/api/v1/ticket/1691"));
    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==, 0);
    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket/"), ==, 0);

    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(second));
    g_assert_cmpstr(ref->state, ==, CLAWT_VENTURE_REF_UNBOUND);
    g_assert_nonnull(strstr(ref->reason, first_reference));
}

/*
 * A result inferred from a turn's end never closes its ticket (VENTURE
 * #491).  Since 0.95.1 the task itself waits in `review` with its
 * delegator as reviewer, written as `review`; the delegator's accept
 * completes it, and an accepted result is `done` even though it began
 * as last words -- the mark stays on the task as a record.  An
 * inference that still completes with nobody to review it (a routine's
 * run) is `review` until the assignee's report clears the mark.
 */
static void
test_inferred_completion_leaves_ticket_in_review(Fixture *fixture,
                                                 gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autofree gchar *in_review = NULL;
    g_autofree gchar *accepted = NULL;
    g_autofree gchar *unreviewed = NULL;
    g_autofree gchar *reported = NULL;

    (void)data;
    drain(fixture);

    /* The turn ended: in review, the delegator reviewing. */
    clawt_task_set_result_inferred(task, TRUE);
    clawt_task_set_reviewer(task, "lead");
    clawt_task_set_review_inferred(task, TRUE);
    clawt_task_set_state(task, CLAWT_TASK_REVIEW);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    in_review = last_patched_status(fixture, "/api/v1/ticket/1");
    g_assert_cmpstr(in_review, ==, "review");

    /* The delegator accepted it: done. */
    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    accepted = last_patched_status(fixture, "/api/v1/ticket/1");
    g_assert_cmpstr(accepted, ==, "done");

    /* Completed on an inference nobody reviewed: back to review. */
    clawt_task_set_reviewer(task, NULL);
    clawt_task_set_review_inferred(task, FALSE);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    unreviewed = last_patched_status(fixture, "/api/v1/ticket/1");
    g_assert_cmpstr(unreviewed, ==, "review");

    /* The assignee's report amends it, clearing the mark: done. */
    clawt_task_set_result_inferred(task, FALSE);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    reported = last_patched_status(fixture, "/api/v1/ticket/1");
    g_assert_cmpstr(reported, ==, "done");
}

/*
 * A note becomes an internal comment, written by its author, once; a
 * second progress note within ten minutes does not.
 */
static void
test_notes_become_comments(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autoptr(JsonNode) comment = NULL;
    const gchar *id = clawt_task_get_id(task);
    gint64 result;
    Sent *sent;
    JsonObject *o;

    (void)data;
    drain(fixture);

    result = clawt_task_store_add_note(fixture->store, id, "scout", "result",
                                       "Fixed in abc123.", NULL);
    clawt_task_store_add_note(fixture->store, id, "scout", "progress",
                              "looking", NULL);
    clawt_task_store_add_note(fixture->store, id, "scout", "progress",
                              "still looking", NULL);
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket_comment"),
                     ==, 2);
    sent = find_sent(fixture, "POST", "/api/v1/ticket_comment");
    g_assert_cmpstr(sent->token, ==, "t-scout");
    o = body_of(sent, &comment);
    g_assert_true(json_object_get_boolean_member(o, "internal"));
    g_assert_cmpint(json_object_get_int_member(o, "ticket_id"), ==, 1);
    g_assert_nonnull(strstr(json_object_get_string_member(o, "body"),
                            "Fixed in abc123."));
    g_assert_cmpint(clawt_task_store_venture_comment(fixture->store, result),
                    ==, 1);
}

/*
 * A progress note whose first send fails is sent later.  The ten-minute
 * gap used to start with the attempt, so the retry met its own mark and
 * dropped the note.
 */
static void
test_a_progress_note_survives_a_failed_send(Fixture *fixture,
                                            gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autoptr(GPtrArray) waiting = NULL;
    const gchar *id = clawt_task_get_id(task);
    gint64 note;
    guint i;

    (void)data;
    drain(fixture);

    note = clawt_task_store_add_note(fixture->store, id, "scout", "progress",
                                     "looking", NULL);
    fixture->unavailable = 1;
    drain(fixture);
    g_assert_cmpint(clawt_task_store_venture_comment(fixture->store, note),
                    ==, 0);

    /* its backoff has passed */
    waiting = clawt_task_store_outbox_due(
        fixture->store, g_get_real_time() / G_USEC_PER_SEC + 3600, 10, NULL);
    g_assert_cmpuint(waiting->len, >, 0);
    for (i = 0; i < waiting->len; i++) {
        ClawtVentureOutboxRow *row = g_ptr_array_index(waiting, i);

        clawt_task_store_outbox_retry(fixture->store, row->id, row->attempts,
                                      0, "due");
    }
    drain(fixture);
    g_assert_cmpint(clawt_task_store_venture_comment(fixture->store, note),
                    >, 0);

    /* and once it is there the gap holds */
    note = clawt_task_store_add_note(fixture->store, id, "scout", "progress",
                                     "still looking", NULL);
    drain(fixture);
    g_assert_cmpint(clawt_task_store_venture_comment(fixture->store, note),
                    ==, 0);
}

/*
 * VENTURE down: the row waits, with the error, and is not due again
 * until its backoff passes.
 */
static void
test_unavailable_backs_off(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(GPtrArray) due = NULL;
    g_autofree gchar *last_error = NULL;
    guint queued = 0;

    (void)data;
    fixture->unavailable = 1;

    task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);

    clawt_task_store_outbox_state(fixture->store, clawt_task_get_id(task),
                                  &queued, NULL, &last_error);
    g_assert_cmpuint(queued, ==, 1);
    g_assert_nonnull(strstr(last_error, "503"));

    due = clawt_task_store_outbox_due(fixture->store,
                                      g_get_real_time() / G_USEC_PER_SEC, 10,
                                      NULL);
    g_assert_cmpuint(due->len, ==, 0);

    /* unless the clock has been set back since: no backoff is that long */
    g_clear_pointer(&due, g_ptr_array_unref);
    due = clawt_task_store_outbox_due(
        fixture->store, g_get_real_time() / G_USEC_PER_SEC - 30 * 86400, 10,
        NULL);
    g_assert_cmpuint(due->len, ==, 1);
    g_assert_null(find_sent(fixture, "POST", "/api/v1/ticket"));
}

typedef struct {
    guint  changes;
    gchar *base;
    gboolean up;
    gchar *detail;
} Health;

static void
on_health(ClawtVentureMirror *mirror, const gchar *base, gboolean up,
          const gchar *detail, gpointer data)
{
    Health *health = data;

    (void)mirror;
    health->changes++;
    g_free(health->base);
    health->base = g_strdup(base);
    health->up = up;
    g_free(health->detail);
    health->detail = g_strdup(detail);
}

/*
 * The mirror already sees every send fail when VENTURE is down, so it
 * says so: one health-changed "down" on the first failure, nothing more
 * for the next ten, and one "up" on the first answer after.  A refusal
 * that VENTURE answered (a 4xx) is VENTURE up.  Before, a down VENTURE
 * was only a retry in the outbox; something had to probe for it.
 */
static void
test_health_changes_once_each_way(Fixture *fixture, gconstpointer data)
{
    Health health = { 0 };
    guint i;

    (void)data;
    g_signal_connect(fixture->mirror, "health-changed",
                     G_CALLBACK(on_health), &health);

    fixture->unavailable = 11;
    for (i = 0; i < 11; i++) {
        g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                              CLAWT_TASK_PENDING);
    }
    drain(fixture);

    g_assert_cmpuint(fixture->sent->len, >=, 11);
    g_assert_cmpuint(health.changes, ==, 1);
    g_assert_false(health.up);
    g_assert_cmpstr(health.base, ==, "http://v.test");
    g_assert_nonnull(strstr(health.detail, "503"));

    {
        g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                              CLAWT_TASK_PENDING);

        g_assert_cmpuint(fixture->unavailable, ==, 0);
        drain(fixture);
    }

    g_assert_cmpuint(health.changes, ==, 2);
    g_assert_true(health.up);

    g_free(health.base);
    g_free(health.detail);
}

/*
 * The first answer since the mirror started is "up".  It used to say
 * nothing, since nobody had been told VENTURE was down -- but the daemon
 * may have been, and come back after VENTURE did: the tasks it restored
 * blocked on external:venture are released by an "up", and none came.
 */
static void
test_first_answer_after_start_is_up(Fixture *fixture, gconstpointer data)
{
    Health health = { 0 };

    (void)data;
    g_signal_connect(fixture->mirror, "health-changed",
                     G_CALLBACK(on_health), &health);

    {
        g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                              CLAWT_TASK_PENDING);
    }
    drain(fixture);

    g_assert_cmpuint(health.changes, ==, 1);
    g_assert_true(health.up);
    g_assert_cmpstr(health.base, ==, "http://v.test");
    g_assert_nonnull(strstr(health.detail, "first answer"));

    /* and once: the next answers are no change */
    {
        g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                              CLAWT_TASK_PENDING);
    }
    drain(fixture);
    g_assert_cmpuint(health.changes, ==, 1);

    g_free(health.base);
    g_free(health.detail);
}

/*
 * A request that never left the process -- the transport could not even
 * make it, a base URL it cannot dial -- is no news of VENTURE.  It was
 * answered with a synchronous 400, and a 400 is "VENTURE answered", so a
 * VENTURE that was down read as back without having been contacted.
 */
static void
test_an_unsent_request_is_no_news(Fixture *fixture, gconstpointer data)
{
    Health health = { 0 };

    (void)data;
    g_signal_connect(fixture->mirror, "health-changed",
                     G_CALLBACK(on_health), &health);

    fixture->unavailable = 1;
    {
        g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                              CLAWT_TASK_PENDING);
    }
    drain(fixture);
    g_assert_cmpuint(health.changes, ==, 1);
    g_assert_false(health.up);

    /* the job is refused as a 400 was, which is a warning of its own */
    fixture->not_sent = 1;
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*not a URL clawtilla can dial*");
    {
        g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                              CLAWT_TASK_PENDING);
    }
    drain(fixture);
    g_test_assert_expected_messages();
    g_assert_cmpuint(fixture->not_sent, ==, 0);
    g_assert_cmpuint(health.changes, ==, 1);
    g_assert_false(health.up);

    g_free(health.base);
    g_free(health.detail);
}

/*
 * The outbox coalesces a task's saves into one row, and a change made
 * while the row was in flight is kept rather than finished away.
 */
static void
test_outbox_coalesces_and_keeps_late_changes(Fixture *fixture,
                                             gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_PENDING);
    g_autoptr(GPtrArray) due = NULL;
    g_autoptr(GPtrArray) again = NULL;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    ClawtVentureOutboxRow *row;

    (void)data;
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));

    due = clawt_task_store_outbox_due(fixture->store, now, 10, NULL);
    g_assert_cmpuint(due->len, ==, 1);
    row = g_ptr_array_index(due, 0);

    /* changed while "in flight" */
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    g_assert_true(clawt_task_store_outbox_finish(fixture->store, row->id,
                                                 row->gen));

    again = clawt_task_store_outbox_due(fixture->store, now + 1, 10, NULL);
    g_assert_cmpuint(again->len, ==, 1);
    g_assert_true(clawt_task_store_outbox_finish(fixture->store,
        ((ClawtVentureOutboxRow *)g_ptr_array_index(again, 0))->id,
        ((ClawtVentureOutboxRow *)g_ptr_array_index(again, 0))->gen));

    g_clear_pointer(&again, g_ptr_array_unref);
    again = clawt_task_store_outbox_due(fixture->store, now + 1, 10, NULL);
    g_assert_cmpuint(again->len, ==, 0);
}

/* The status a ticket shows for each task state. */
static void
test_status_map(void)
{
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_UNASSIGNED),
                    ==, "triage");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_PENDING),
                    ==, "todo");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_RUNNING),
                    ==, "in_progress");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_BLOCKED),
                    ==, "blocked");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_FAILED),
                    ==, "blocked");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_STALLED),
                    ==, "blocked");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_REVIEW),
                    ==, "review");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_RANKING),
                    ==, "review");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_AWAITING_PICK),
                    ==, "review");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_COMPLETED),
                    ==, "done");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_CHOSEN),
                    ==, "done");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_CANCELLED),
                    ==, "cancelled");
    g_assert_cmpstr(clawt_venture_mirror_ticket_status(CLAWT_TASK_NOT_CHOSEN),
                    ==, "cancelled");
}

/* Without the mirror on, the store writes no outbox at all. */
static void
test_no_outbox_without_mirror(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(GPtrArray) due = NULL;

    (void)data;
    clawt_task_store_set_mirror(fixture->store, FALSE);
    task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    clawt_task_store_add_note(fixture->store, clawt_task_get_id(task),
                              "scout", "result", "x", NULL);

    due = clawt_task_store_outbox_due(fixture->store,
                                      g_get_real_time() / G_USEC_PER_SEC, 10,
                                      NULL);
    g_assert_cmpuint(due->len, ==, 0);
}

/* ── The reverse direction (0.45.0) ──────────────────────────────── */

static void
rec_cancel(gpointer data, const gchar *task_id, const gchar *who)
{
    Fixture *fixture = data;

    (void)who;
    g_ptr_array_add(fixture->inbound, g_strdup_printf("cancel %s", task_id));
}

static void
rec_review(gpointer data, const gchar *task_id, gboolean accept,
           const gchar *notes, const gchar *who)
{
    Fixture *fixture = data;

    (void)notes;
    (void)who;
    g_ptr_array_add(fixture->inbound, g_strdup_printf(
        "%s %s", accept ? "accept" : "changes", task_id));
}

static void
rec_comment(gpointer data, const gchar *task_id, const gchar *who,
            const gchar *party, const gchar *text)
{
    Fixture *fixture = data;

    g_free(fixture->party);
    fixture->party = g_strdup(party);

    g_ptr_array_add(fixture->inbound, g_strdup_printf(
        "comment %s %s: %s", task_id, who, text));
}

static gchar *
rec_intake(gpointer data, const gchar *agent_id, gint64 ticket,
           const gchar *title, const gchar *description, const gchar *url,
           const gchar *from_agent)
{
    Fixture *fixture = data;
    g_autoptr(ClawtTask) task = NULL;

    /* its outbox row is ahead of the new task's */
    if (fixture->cancel_at_intake != NULL) {
        clawt_task_set_state(fixture->cancel_at_intake, CLAWT_TASK_CANCELLED);
        g_assert_true(clawt_task_store_save(fixture->store,
                                            fixture->cancel_at_intake, NULL,
                                            NULL));
    }

    task = save_task(fixture, "user", agent_id, CLAWT_TASK_PENDING);

    (void)description;
    g_free(fixture->intake_url);
    fixture->intake_url = g_strdup(url);
    g_free(fixture->intake_task);
    fixture->intake_task = g_strdup(clawt_task_get_id(task));

    /* as the daemon does: "#<ticket> <title>", cut to the task limit */
    if (fixture->name_intake) {
        g_autofree gchar *named = g_strdup_printf("#%" G_GINT64_FORMAT " %s",
                                                  ticket, title);

        clawt_task_set_title(task, named);
        g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    }

    g_ptr_array_add(fixture->inbound, g_strdup_printf(
        "intake %" G_GINT64_FORMAT " %s %s%s%s", ticket, agent_id, title,
        from_agent != NULL ? " from " : "",
        from_agent != NULL ? from_agent : ""));

    /* the task it made is one more open task, as the daemon counts */
    g_hash_table_insert(fixture->open_tasks, g_strdup(agent_id),
        GINT_TO_POINTER(GPOINTER_TO_INT(g_hash_table_lookup(
            fixture->open_tasks, agent_id)) + 1));

    return g_strdup(clawt_task_get_id(task));
}

/* Every account in the fixture is a fleet agent; "user" is not. */
static gint
rec_standing(gpointer data, const gchar *agent_id, gboolean *leads)
{
    Fixture *fixture = data;

    if (g_strcmp0(agent_id, "user") == 0)
        return -1;

    *leads = (g_strcmp0(agent_id, fixture->leads) == 0);
    return GPOINTER_TO_INT(g_hash_table_lookup(fixture->open_tasks, agent_id));
}

static void
rec_done(gpointer data, const gchar *task_id, const gchar *who)
{
    Fixture *fixture = data;

    (void)who;
    g_ptr_array_add(fixture->inbound, g_strdup_printf("done %s", task_id));
}

static const ClawtVentureMirrorInbound recorder = {
    rec_cancel, rec_review, rec_comment, rec_intake, rec_standing, rec_done
};

static gboolean
inbound_has(Fixture *fixture, const gchar *line)
{
    guint i;

    for (i = 0; i < fixture->inbound->len; i++) {
        if (g_strcmp0(g_ptr_array_index(fixture->inbound, i), line) == 0)
            return TRUE;
    }

    return FALSE;
}

static void
poll(Fixture *fixture)
{
    clawt_venture_mirror_poll(fixture->mirror);
    drain(fixture);
}

/* A ticket JSON as VENTURE lists it, for one of this host's tasks. */
static gchar *
changed_ticket(const gchar *task_id, gint64 version, const gchar *status)
{
    return g_strdup_printf(
        "[{\"id\":1,\"version\":%" G_GINT64_FORMAT ",\"status\":\"%s\","
        "\"external_ref\":\"clawtilla:%s:%s\","
        "\"updated_at\":\"2026-11-16T10:00:00Z\"}]",
        version, status, g_get_host_name(), task_id);
}

/*
 * A person cancels the ticket: the task is cancelled, once.  The mirror's
 * own write -- no newer than its receipt -- is not read back as anybody's.
 */
static void
test_cancel_in_venture_cancels_once(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    const gchar *id = clawt_task_get_id(task);

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);

    /* its own write, version 1: nothing */
    fixture->changed = changed_ticket(id, 1, "cancelled");
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 0);

    /* a person's, version 2: cancelled */
    g_free(fixture->changed);
    fixture->changed = changed_ticket(id, 2, "cancelled");
    poll(fixture);
    {
        g_autofree gchar *line = g_strdup_printf("cancel %s", id);

        g_assert_true(inbound_has(fixture, line));
    }
    g_assert_cmpuint(fixture->inbound->len, ==, 1);

    /* read again: not again */
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/* A stalled task has ended, and its ticket can still call it off (#921). */
static void
test_cancel_in_venture_reaches_a_stalled_task(Fixture       *fixture,
                                              gconstpointer  data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_STALLED);
    g_autofree gchar *line = g_strdup_printf("cancel %s",
                                             clawt_task_get_id(task));

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);

    fixture->changed = changed_ticket(clawt_task_get_id(task), 2,
                                      "cancelled");
    poll(fixture);
    g_assert_true(inbound_has(fixture, line));
}

/* Review has two doors: done on the ticket accepts the task in review. */
static void
test_done_in_venture_accepts_review(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_REVIEW);
    g_autofree gchar *line = g_strdup_printf("accept %s",
                                             clawt_task_get_id(task));

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);

    fixture->changed = changed_ticket(clawt_task_get_id(task), 2, "done");
    poll(fixture);
    g_assert_true(inbound_has(fixture, line));
}

/*
 * VENTURE #1013: done on the ticket finishes a task that waits on
 * somebody, and is nothing to one held for other tasks.
 */
static void
test_done_in_venture_ends_a_wait(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_BLOCKED);
    g_autofree gchar *line = g_strdup_printf("done %s",
                                             clawt_task_get_id(task));

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);

    /* held by a blocker: left as the person set it */
    fixture->changed = changed_ticket(clawt_task_get_id(task), 2, "done");
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 0);

    clawt_task_set_waiting_on(task, "operator");
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    g_free(fixture->changed);
    fixture->changed = changed_ticket(clawt_task_get_id(task), 9, "done");
    poll(fixture);
    g_assert_true(inbound_has(fixture, line));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/*
 * VENTURE #1013: a comment says whose it is, since only the party a task
 * waits on answers it.  A person is the operator, an account of ours its
 * agent, and a token nobody here knows neither.
 */
static void
test_a_comment_names_its_party(Fixture *fixture, gconstpointer data)
{
    static const struct {
        const gchar *author;
        const gchar *party;
    } cases[] = {
        { "alice", "operator" },
        { "lead-bot", "lead" },
        { "API token #999", NULL }
    };
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    guint i;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);
    fixture->comments = g_strdup(
        "[{\"id\":4,\"ticket_id\":1,\"author\":\"alice\",\"body\":\"old\"}]");
    poll(fixture);

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_free(fixture->comments);
        fixture->comments = g_strdup_printf(
            "[{\"id\":%u,\"ticket_id\":1,\"author\":\"%s\","
            "\"body\":\"x\"}]", 10 + i, cases[i].author);
        poll(fixture);
        g_assert_cmpuint(fixture->inbound->len, ==, i + 1);
        g_assert_cmpstr(fixture->party, ==, cases[i].party);
    }
}

/*
 * Comments: none on the first pass (a baseline, not a replay); then a
 * person's is delivered, and the mirror's own and the assignee's own
 * are not.
 */
static void
test_comments_come_back(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autofree gchar *line = NULL;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);

    fixture->comments = g_strdup(
        "[{\"id\":4,\"ticket_id\":1,\"author\":\"alice\",\"body\":\"old\"}]");
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 0);
    /* the baseline is what came before the mirror started */
    g_assert_nonnull(find_sent(fixture, "GET",
                               "/api/v1/ticket_comment?created_at__lt="));

    g_free(fixture->comments);
    fixture->comments = g_strdup_printf(
        "[{\"id\":6,\"ticket_id\":1,\"author\":\"alice\",\"body\":\"why?\"},"
        " {\"id\":7,\"ticket_id\":1,\"author\":\"API token #t-scout\","
        "  \"body\":\"mine\",\"external_ref\":\"clawtilla:%s:note:3\"},"
        " {\"id\":8,\"ticket_id\":1,\"author\":\"scout-bot\",\"body\":\"me\"}]",
        g_get_host_name());
    poll(fixture);

    line = g_strdup_printf("comment %s alice: why?", clawt_task_get_id(task));
    g_assert_true(inbound_has(fixture, line));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
    g_assert_nonnull(find_sent(fixture, "GET",
        "/api/v1/ticket_comment?ticket_id__in=1&id__gt=5"));
}

/* How often a comment saying @text reached anybody. */
static guint
count_comments(Fixture *fixture, const gchar *text)
{
    guint i;
    guint n = 0;

    for (i = 0; i < fixture->inbound->len; i++) {
        const gchar *line = g_ptr_array_index(fixture->inbound, i);

        if (g_str_has_prefix(line, "comment ") && g_str_has_suffix(line, text))
            n++;
    }

    return n;
}

/*
 * A comment is said once, whichever accounts read it and whenever: one
 * whose reads failed for a pass comes to it later, with a cursor of its
 * own that says it is new.  And one the later account alone still has to
 * read is not lost for it.
 */
static void
test_a_comment_is_said_once(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    static const gchar *late[] = {
        "http://v.test|lead|comments", "http://v.test|scout|comments", NULL
    };
    guint i;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);
    poll(fixture);

    fixture->comments = g_strdup(
        "[{\"id\":7,\"ticket_id\":1,\"author\":\"alice\",\"body\":\"why?\"}]");
    poll(fixture);
    g_assert_cmpuint(count_comments(fixture, "why?"), ==, 1);

    /* an account that is behind, whichever it is, reads it again */
    for (i = 0; late[i] != NULL; i++) {
        clawt_task_store_put_venture_cursor(fixture->store, late[i], "5");
        poll(fixture);
        g_assert_cmpuint(count_comments(fixture, "why?"), ==, 1);
    }

    g_free(fixture->comments);
    fixture->comments = g_strdup(
        "[{\"id\":6,\"ticket_id\":1,\"author\":\"alice\",\"body\":\"missed\"},"
        " {\"id\":7,\"ticket_id\":1,\"author\":\"alice\",\"body\":\"why?\"}]");
    poll(fixture);
    g_assert_cmpuint(count_comments(fixture, "missed"), ==, 1);
    g_assert_cmpuint(count_comments(fixture, "why?"), ==, 1);
}

#define TWO_ORGANIZATIONS \
    "[{\"organization_id\":1,\"organization\":\"Anyware\",\"role\":\"editor\"}," \
    " {\"organization_id\":2,\"organization\":\"Personal\",\"role\":\"editor\"}]"

/* The time the last comment baseline sent with @token counts from. */
static const gchar *
baseline_of(Fixture *fixture, const gchar *token, gboolean second)
{
    const gchar *head = "/api/v1/ticket_comment?created_at__lt=";
    const gchar *found = NULL;
    guint i;

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_str_has_prefix(sent->url, head) &&
            g_strcmp0(sent->token, token) == 0 &&
            (strstr(sent->url, "organization_id=2") != NULL) == second)
            found = sent->url + strlen(head);
    }

    return found;
}

/*
 * An account added while the daemon runs, and an organization an account
 * comes to reach, start from when they came: counted from the mirror's
 * own start, every comment made since was delivered again.
 */
static void
test_a_later_account_starts_from_when_it_came(Fixture *fixture,
                                              gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autofree gchar *first = NULL;

    (void)data;
    fixture->memberships = g_strdup("[{\"organization_id\":1}]");
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);
    poll(fixture);
    first = g_strndup(baseline_of(fixture, "t-lead", FALSE), 24);

    g_usleep(1100 * G_TIME_SPAN_MILLISECOND);

    /* a new account; and lead's rotated token reaches a second one */
    clawt_venture_mirror_set_account(fixture->mirror, "helper",
                                     "books-helper", "http://v.test",
                                     "t-helper");
    g_free(fixture->memberships);
    fixture->memberships = g_strdup(TWO_ORGANIZATIONS);
    clawt_venture_mirror_set_account(fixture->mirror, "lead", "books-lead",
                                     "http://v.test", "t-lead-2");
    poll(fixture);

    g_assert_nonnull(baseline_of(fixture, "t-helper", FALSE));
    g_assert_cmpint(strncmp(baseline_of(fixture, "t-helper", FALSE), first,
                            24), >, 0);
    g_assert_nonnull(baseline_of(fixture, "t-lead-2", TRUE));
    g_assert_cmpint(strncmp(baseline_of(fixture, "t-lead-2", TRUE), first,
                            24), >, 0);
}

/*
 * A todo ticket assigned to an agent's VENTURE user, from no other
 * system, becomes a task once; the outbox then writes its reference.
 */
static void
test_intake_once_then_referenced(Fixture *fixture, gconstpointer data)
{
    g_autoptr(JsonNode) patch = NULL;
    Sent *sent;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    fixture->assigned = g_strdup(
        "[{\"id\":30,\"version\":3,\"title\":\"Do X\",\"description\":\"d\","
        "  \"status\":\"todo\",\"external_ref\":\"\"},"
        " {\"id\":31,\"version\":1,\"title\":\"Theirs\",\"status\":\"todo\","
        "  \"external_ref\":\"jira:ABC-1\"},"
        " {\"id\":32,\"version\":1,\"title\":\"From a person\","
        "  \"status\":\"todo\"}]");

    poll(fixture);
    /* lead's own account assigned it: a delegation from lead */
    g_assert_true(inbound_has(fixture, "intake 30 scout Do X from lead"));
    /* a person's assignment: from the operator */
    g_assert_true(inbound_has(fixture, "intake 32 scout From a person"));
    g_assert_cmpuint(fixture->inbound->len, ==, 2);

    /* the outbox brings the ticket up to the task, reference first */
    sent = find_sent(fixture, "PATCH", "/api/v1/ticket/30");
    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-scout");
    g_assert_nonnull(g_strrstr(json_object_get_string_member(
        body_of(sent, &patch), "external_ref"), "clawtilla:"));
    g_assert_cmpint(json_object_get_int_member(json_node_get_object(patch),
                                               "version"), ==, 3);
    g_assert_null(find_sent(fixture, "POST", "/api/v1/ticket"));

    /* the same tickets on the next pass: not again */
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 2);
}

/* How many times intake took @ticket, by the line the recorder kept. */
static guint
count_intakes_of(Fixture *fixture, gint64 ticket)
{
    g_autofree gchar *head = g_strdup_printf("intake %" G_GINT64_FORMAT " ",
                                             ticket);
    guint i;
    guint intakes = 0;

    for (i = 0; i < fixture->inbound->len; i++)
        if (g_str_has_prefix(g_ptr_array_index(fixture->inbound, i), head))
            intakes++;

    return intakes;
}

/* Ticket 30 as VENTURE lists it: todo, carrying @ext (NULL: none). */
static gchar *
ticket_30(const gchar *ext)
{
    return g_strdup_printf(
        "{\"id\":30,\"version\":9,\"title\":\"Do X\",\"description\":\"d\","
        " \"status\":\"todo\",\"external_ref\":\"%s\"}",
        ext != NULL ? ext : "");
}

/*
 * Ticket 30 is taken in, its task reaches @state, and the ticket is todo
 * again for the next pass, with its reference cleared or, @keep_ref, as
 * the mirror wrote it.  @end_written FALSE: VENTURE refuses the write of
 * the task's ending, so the ticket still shows what the task last was.
 * @pending: tickets of this many pending tasks of the same agent, todo and
 * referenced, listed ahead of it.  Returns how many times intake took 30.
 */
static guint
intakes_of_ticket_put_back(Fixture        *fixture,
                           ClawtTaskState  state,
                           gboolean        keep_ref,
                           gboolean        end_written,
                           guint           pending)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(GString) rows = g_string_new("[");
    g_autofree gchar *ref = NULL;
    g_autofree gchar *again = NULL;
    guint i;

    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    again = ticket_30(NULL);
    fixture->assigned = g_strdup_printf("[%s]", again);
    g_clear_pointer(&again, g_free);

    poll(fixture);
    g_assert_cmpuint(count_intakes_of(fixture, 30), ==, 1);

    /* the agent's pending tasks: each files its ticket and references it */
    for (i = 0; i < pending; i++) {
        g_autoptr(ClawtTask) other = save_task(fixture, "lead", "scout",
                                               CLAWT_TASK_PENDING);

        drain(fixture);
        g_string_append_printf(rows,
            "{\"id\":%" G_GINT64_FORMAT ",\"version\":2,\"title\":\"Queued\","
            " \"status\":\"todo\",\"external_ref\":\"clawtilla:%s:%s\"},",
            fixture->next_ticket, g_get_host_name(),
            clawt_task_get_id(other));
    }

    if (!end_written)
        fixture->patch_status = 503;

    task = clawt_task_store_get(fixture->store, fixture->intake_task);
    g_assert_nonnull(task);
    clawt_task_set_state(task, state);
    clawt_task_set_result_inferred(task, fixture->inferred);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    ref = g_strdup_printf("clawtilla:%s:%s", g_get_host_name(),
                          clawt_task_get_id(task));
    again = ticket_30(keep_ref ? ref : NULL);
    g_string_append_printf(rows, "%s]", again);
    g_free(fixture->assigned);
    fixture->assigned = g_string_free(g_steal_pointer(&rows), FALSE);

    poll(fixture);
    return count_intakes_of(fixture, 30);
}

static guint
intakes_of_ticket_put_back_after_its_task_reached(Fixture        *fixture,
                                                  ClawtTaskState  state)
{
    return intakes_of_ticket_put_back(fixture, state, FALSE, TRUE, 0);
}

static void
test_intake_retakes_ticket_put_back_after_its_task_completed(
    Fixture *fixture, gconstpointer data)
{
    (void)data;
    g_assert_cmpuint(intakes_of_ticket_put_back_after_its_task_reached(
                         fixture, CLAWT_TASK_COMPLETED), ==, 2);
}

static gchar *
reference_of(const gchar *task_id)
{
    return g_strdup_printf("clawtilla:%s:%s", g_get_host_name(), task_id);
}

static const gchar *
kept_ticket_field(Fixture *fixture, const gchar *field)
{
    return json_object_get_string_member(fixture->kept_ticket, field);
}

static void
move_task_and_drain(Fixture *fixture, ClawtTask *task, ClawtTaskState state)
{
    guint queued = 0;

    clawt_task_set_state(task, state);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    clawt_task_store_outbox_state(fixture->store, clawt_task_get_id(task),
                                  &queued, NULL, NULL);
    g_assert_cmpuint(queued, ==, 1);

    drain(fixture);
    clawt_task_store_outbox_state(fixture->store, clawt_task_get_id(task),
                                  &queued, NULL, NULL);
    g_assert_cmpuint(queued, ==, 0);
}

/* The ticket is kept as the mirror filed it, and shows the stall. */
static ClawtTask *
stalled_task_with_a_kept_ticket(Fixture *fixture)
{
    ClawtTask *task = save_task(fixture, "lead", "scout", CLAWT_TASK_RUNNING);
    g_autofree gchar *reference = reference_of(clawt_task_get_id(task));
    g_autoptr(JsonNode) filed = NULL;

    drain(fixture);
    fixture->kept_ticket = json_object_ref(
        body_of(find_sent(fixture, "POST", "/api/v1/ticket"), &filed));
    json_object_set_int_member(fixture->kept_ticket, "id",
                               fixture->next_ticket);
    json_object_set_int_member(fixture->kept_ticket, "version", 1);

    move_task_and_drain(fixture, task, CLAWT_TASK_STALLED);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "blocked");
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpuint(fixture->kept_ticket_conflicts, ==, 0);

    return task;
}

/*
 * A stalled task no longer holds its ticket, so intake gives a ticket put
 * back to todo to a new task -- and the stalled one can still be cancelled.
 */
static void
test_stalled_tasks_cancel_leaves_a_ticket_intake_gave_to_a_newer_task(
    Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) stalled = NULL;
    g_autoptr(ClawtTask) newer = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *reference = NULL;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    stalled = stalled_task_with_a_kept_ticket(fixture);

    kept_ticket_set(fixture, "status", "todo");
    text = kept_ticket_text(fixture);
    fixture->assigned = g_strdup_printf("[%s]", text);
    poll(fixture);

    g_assert_cmpuint(count_intakes_of(fixture, fixture->next_ticket), ==, 1);
    newer = clawt_task_store_get(fixture->store, fixture->intake_task);
    g_assert_nonnull(newer);
    move_task_and_drain(fixture, newer, CLAWT_TASK_RUNNING);
    reference = reference_of(clawt_task_get_id(newer));
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "in_progress");

    move_task_and_drain(fixture, stalled, CLAWT_TASK_CANCELLED);
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "in_progress");
}

/* The newer task's reference was written by hand; the mirror skipped it. */
static void
test_stalled_tasks_cancel_leaves_a_done_ticket_that_names_a_newer_task(
    Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) stalled = stalled_task_with_a_kept_ticket(fixture);
    g_autoptr(ClawtTask) newer = save_task(fixture, "lead", "scout",
                                           CLAWT_TASK_RUNNING);
    g_autofree gchar *reference = reference_of(clawt_task_get_id(newer));

    (void)data;
    bind_named_ticket(fixture, newer, fixture->next_ticket);
    drain(fixture);
    kept_ticket_set(fixture, "external_ref", reference);
    kept_ticket_set(fixture, "status", "done");

    move_task_and_drain(fixture, stalled, CLAWT_TASK_CANCELLED);
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "done");
}

static void
test_stalled_tasks_cancel_is_written_over_an_edit_to_its_own_ticket(
    Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) stalled = stalled_task_with_a_kept_ticket(fixture);

    (void)data;
    kept_ticket_set(fixture, "priority", "high");

    move_task_and_drain(fixture, stalled, CLAWT_TASK_CANCELLED);
    g_assert_cmpuint(fixture->kept_ticket_conflicts, ==, 1);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "cancelled");
    g_assert_cmpstr(kept_ticket_field(fixture, "priority"), ==, "high");
}

static void
test_stalled_tasks_cancel_is_written_to_its_own_ticket(Fixture *fixture,
                                                       gconstpointer data)
{
    g_autoptr(ClawtTask) stalled = stalled_task_with_a_kept_ticket(fixture);

    (void)data;
    move_task_and_drain(fixture, stalled, CLAWT_TASK_CANCELLED);
    g_assert_cmpuint(fixture->kept_ticket_conflicts, ==, 0);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "cancelled");
}

/* Puts the kept ticket back to todo and has intake read it. */
static void
put_back_and_poll(Fixture *fixture)
{
    g_autofree gchar *text = NULL;

    kept_ticket_set(fixture, "status", "todo");
    text = kept_ticket_text(fixture);
    g_free(fixture->assigned);
    fixture->assigned = g_strdup_printf("[%s]", text);
    poll(fixture);
}

/* A stalled task whose ticket intake then gave to a newer, running one. */
static ClawtTask *
stalled_task_whose_ticket_went_on(Fixture *fixture, ClawtTask **newer)
{
    ClawtTask *stalled;

    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    stalled = stalled_task_with_a_kept_ticket(fixture);

    put_back_and_poll(fixture);
    g_assert_cmpuint(count_intakes_of(fixture, fixture->next_ticket), ==, 1);

    *newer = clawt_task_store_get(fixture->store, fixture->intake_task);
    g_assert_nonnull(*newer);
    move_task_and_drain(fixture, *newer, CLAWT_TASK_RUNNING);

    return stalled;
}

/* The ticket is @newer's, running, and was not written to since @version. */
static void
assert_ticket_untouched(Fixture *fixture, ClawtTask *newer, gint64 version)
{
    g_autofree gchar *reference = reference_of(clawt_task_get_id(newer));
    g_autofree gchar *text = kept_ticket_text(fixture);
    guint i;

    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "in_progress");
    g_assert_cmpint(json_object_get_int_member(fixture->kept_ticket,
                                               "version"), ==, version);

    /* and the next poll finds nobody's decision on it */
    g_free(fixture->changed);
    fixture->changed = g_strdup_printf("[%s]", text);
    g_clear_pointer(&fixture->assigned, g_free);
    poll(fixture);

    for (i = 0; i < fixture->inbound->len; i++)
        g_assert_false(g_str_has_prefix(
            g_ptr_array_index(fixture->inbound, i), "cancel "));
}

/* What the older task goes through once its ticket is another's. */
typedef struct {
    ClawtTaskState states[4];
    guint          n;
} Afterlife;

static const Afterlife afterlife_cancelled = { { CLAWT_TASK_CANCELLED }, 1 };
static const Afterlife afterlife_accepted = { { CLAWT_TASK_COMPLETED }, 1 };
static const Afterlife afterlife_retried_then_cancelled = {
    { CLAWT_TASK_PENDING, CLAWT_TASK_RUNNING, CLAWT_TASK_CANCELLED }, 3
};
static const Afterlife afterlife_retried_and_done = {
    { CLAWT_TASK_PENDING, CLAWT_TASK_RUNNING, CLAWT_TASK_COMPLETED }, 3
};

/*
 * Whatever becomes of a task whose ticket went on to another, nothing of
 * it reaches the ticket: no status, no comment, and no second ticket filed
 * in its place.  The requests are what is looked at, not only the ticket's
 * end: a retry brings the older task's version up to date, and its cancel
 * is then accepted with no 409 to notice anything by (VENTURE #1089).
 */
static void
test_older_task_writes_nothing_to_a_ticket_gone_on(Fixture      *fixture,
                                                   gconstpointer data)
{
    const Afterlife *after = data;
    g_autoptr(ClawtTask) stalled = NULL;
    g_autoptr(ClawtTask) newer = NULL;
    g_autoptr(ClawtVentureRef) ref = NULL;
    g_autoptr(JsonNode) shown = NULL;
    gint64 version;
    guint i;

    stalled = stalled_task_whose_ticket_went_on(fixture, &newer);
    version = json_object_get_int_member(fixture->kept_ticket, "version");
    g_ptr_array_set_size(fixture->sent, 0);

    for (i = 0; i < after->n; i++) {
        move_task_and_drain(fixture, stalled, after->states[i]);
        clawt_task_store_add_note(fixture->store, clawt_task_get_id(stalled),
                                  "scout", "result", "the older task's", NULL);
        drain(fixture);
        g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket/"), ==,
                         0);
        g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==,
                         0);
        assert_ticket_untouched(fixture, newer, version);
    }

    /* the operator sees which task has it */
    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(stalled));
    g_assert_cmpstr(ref->state, ==, CLAWT_VENTURE_REF_PASSED);
    shown = clawt_venture_mirror_describe(fixture->store,
                                          clawt_task_get_id(stalled), NULL);
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(shown), "state"), ==, "skipped");
    g_assert_nonnull(strstr(json_object_get_string_member(
        json_node_get_object(shown), "reason"), clawt_task_get_id(newer)));

    /*
     * The newer task's own updates still land, and the older one -- whose
     * ending was never written -- does not hold the ticket back from
     * intake, nor does it hold it by being open again.
     */
    move_task_and_drain(fixture, newer, CLAWT_TASK_COMPLETED);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "done");
    put_back_and_poll(fixture);
    g_assert_cmpuint(count_intakes_of(fixture, fixture->next_ticket), ==, 2);
}

/*
 * The older task is cancelled once intake has the ticket for the newer
 * one, ahead of the newer one's first write: the ticket still carries the
 * older task's reference and version, so VENTURE would take the cancel.
 */
static void
test_cancel_before_the_newer_tasks_first_write(Fixture      *fixture,
                                               gconstpointer data)
{
    g_autoptr(ClawtTask) stalled = NULL;
    g_autofree gchar *reference = NULL;
    guint i;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    stalled = stalled_task_with_a_kept_ticket(fixture);
    fixture->cancel_at_intake = stalled;
    g_ptr_array_set_size(fixture->sent, 0);

    put_back_and_poll(fixture);
    fixture->cancel_at_intake = NULL;
    g_assert_cmpuint(count_intakes_of(fixture, fixture->next_ticket), ==, 1);

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_strcmp0(sent->method, "PATCH") == 0)
            g_assert_null(strstr(sent->body, "cancelled"));
    }

    reference = reference_of(fixture->intake_task);
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "todo");
}

/*
 * A store written before the older task was marked: both tasks are linked
 * to the ticket as if it were theirs.  The newer one has it.
 */
static void
test_two_linked_tasks_of_an_older_store(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) stalled = NULL;
    g_autoptr(ClawtTask) newer = NULL;
    g_autoptr(ClawtVentureRef) ref = NULL;
    gint64 version;

    (void)data;
    stalled = stalled_task_whose_ticket_went_on(fixture, &newer);
    version = json_object_get_int_member(fixture->kept_ticket, "version");

    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(stalled));
    g_free(ref->state);
    ref->state = g_strdup("synced");
    ref->version = version;
    g_assert_true(clawt_task_store_put_venture_ref(fixture->store, ref, NULL));

    move_task_and_drain(fixture, stalled, CLAWT_TASK_CANCELLED);
    assert_ticket_untouched(fixture, newer, version);
}

/*
 * The same, but the ticket is named in a second delegation rather than
 * taken by intake, and still says what the stalled task left on it.
 */
static void
test_second_delegation_takes_a_stalled_tasks_ticket(Fixture      *fixture,
                                                    gconstpointer data)
{
    const Afterlife *after = data;
    g_autoptr(ClawtTask) stalled = stalled_task_with_a_kept_ticket(fixture);
    g_autoptr(ClawtTask) newer = save_task(fixture, "lead", "scout",
                                           CLAWT_TASK_RUNNING);
    gint64 version;
    guint i;

    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    bind_named_ticket(fixture, newer, fixture->next_ticket);
    drain(fixture);
    version = json_object_get_int_member(fixture->kept_ticket, "version");
    assert_ticket_untouched(fixture, newer, version);

    for (i = 0; i < after->n; i++) {
        move_task_and_drain(fixture, stalled, after->states[i]);
        assert_ticket_untouched(fixture, newer, version);
    }

    move_task_and_drain(fixture, newer, CLAWT_TASK_COMPLETED);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "done");
}

/* As the daemon's task.venture_retry does for a task that is not synced. */
static gboolean
retry_and_drain(Fixture *fixture, ClawtTask *task)
{
    gboolean again = clawt_venture_mirror_look_again(fixture->store, task);

    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);
    return again;
}

static void
assert_ref_state(Fixture *fixture, ClawtTask *task, const gchar *state)
{
    g_autoptr(ClawtVentureRef) ref = clawt_task_store_venture_ref(
        fixture->store, clawt_task_get_id(task));

    g_assert_nonnull(ref);
    g_assert_cmpstr(ref->state, ==, state);
}

/*
 * A task skipped because its ticket was another system's gets it when the
 * operator clears the reference and retries, and not before.
 */
static void
test_retry_reads_a_skipped_tasks_ticket_again(Fixture      *fixture,
                                              gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autofree gchar *reference = reference_of(clawt_task_get_id(task));

    (void)data;
    fixture->kept_ticket = json_object_new();
    json_object_set_int_member(fixture->kept_ticket, "id", 1691);
    json_object_set_int_member(fixture->kept_ticket, "version", 4);
    json_object_set_string_member(fixture->kept_ticket, "status", "todo");
    json_object_set_string_member(fixture->kept_ticket, "external_ref",
                                  "jira:ABC-1");
    bind_named_ticket(fixture, task, 1691);
    drain(fixture);
    assert_ref_state(fixture, task, CLAWT_VENTURE_REF_UNBOUND);

    /* still another system's */
    g_assert_true(retry_and_drain(fixture, task));
    assert_ref_state(fixture, task, CLAWT_VENTURE_REF_UNBOUND);
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==,
                    "jira:ABC-1");

    kept_ticket_set(fixture, "external_ref", "");
    g_assert_true(retry_and_drain(fixture, task));
    assert_ref_state(fixture, task, "synced");
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "in_progress");

    /* nothing to look at again once it has it */
    g_assert_false(retry_and_drain(fixture, task));
}

/*
 * A task whose ticket went on, retried and still going: the mirror's Retry
 * gives it the ticket back once the other task has ended, never before,
 * and the other is then the one that writes nothing.
 */
static void
test_retry_takes_a_ticket_back_after_its_next_task(Fixture      *fixture,
                                                   gconstpointer data)
{
    g_autoptr(ClawtTask) older = NULL;
    g_autoptr(ClawtTask) newer = NULL;
    g_autofree gchar *reference = NULL;

    (void)data;
    older = stalled_task_whose_ticket_went_on(fixture, &newer);
    reference = reference_of(clawt_task_get_id(older));

    /* an ended task has nothing to ask for */
    g_assert_false(retry_and_drain(fixture, older));
    assert_ref_state(fixture, older, CLAWT_VENTURE_REF_PASSED);

    move_task_and_drain(fixture, older, CLAWT_TASK_RUNNING);
    g_assert_true(retry_and_drain(fixture, older));
    assert_ref_state(fixture, older, CLAWT_VENTURE_REF_UNBOUND);
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), !=, reference);

    move_task_and_drain(fixture, newer, CLAWT_TASK_STALLED);
    g_assert_true(retry_and_drain(fixture, older));
    assert_ref_state(fixture, older, "synced");
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "in_progress");

    move_task_and_drain(fixture, newer, CLAWT_TASK_CANCELLED);
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "in_progress");
}

/*
 * A second delegation of a stalled task's ticket, not handed over yet: the
 * ticket is still the stalled task's, whose cancel is written, and nobody
 * else may take it.  Handed over, it is the new task's.
 */
static void
test_undecided_delegation_has_not_taken_the_ticket(Fixture      *fixture,
                                                   gconstpointer data)
{
    g_autoptr(ClawtTask) stalled = stalled_task_with_a_kept_ticket(fixture);
    g_autoptr(ClawtTask) newer = save_task(fixture, "lead", "scout",
                                           CLAWT_TASK_PENDING);
    const gchar *id = clawt_task_get_id(newer);
    g_autofree gchar *reference = reference_of(id);

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    clawt_venture_mirror_name_ticket(fixture->store, id,
                                     fixture->next_ticket);
    drain(fixture);
    assert_ref_state(fixture, newer, "synced");
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "blocked");

    move_task_and_drain(fixture, stalled, CLAWT_TASK_CANCELLED);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "cancelled");
    put_back_and_poll(fixture);
    g_assert_cmpuint(count_intakes_of(fixture, fixture->next_ticket), ==, 0);

    g_assert_true(clawt_venture_mirror_hand_over_ticket(fixture->store, id));
    g_assert_false(clawt_venture_mirror_hand_over_ticket(fixture->store, id));
    move_task_and_drain(fixture, newer, CLAWT_TASK_RUNNING);
    g_assert_cmpstr(kept_ticket_field(fixture, "external_ref"), ==, reference);
    g_assert_cmpstr(kept_ticket_field(fixture, "status"), ==, "in_progress");
    assert_ref_state(fixture, stalled, CLAWT_VENTURE_REF_PASSED);
}

/*
 * Refused while VENTURE is being asked for the ticket: the answer does not
 * take it over after all.  And the refused task, cancelled, does not keep
 * intake from the ticket.
 */
static void
test_refusal_while_the_ticket_is_read(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_PENDING);
    const gchar *id = clawt_task_get_id(task);

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    fixture->kept_ticket = json_object_new();
    json_object_set_int_member(fixture->kept_ticket, "id", 1691);
    json_object_set_int_member(fixture->kept_ticket, "version", 4);
    json_object_set_string_member(fixture->kept_ticket, "title", "Port it");
    json_object_set_string_member(fixture->kept_ticket, "status", "todo");
    json_object_set_string_member(fixture->kept_ticket, "external_ref", "");

    clawt_venture_mirror_name_ticket(fixture->store, id, 1691);
    clawt_venture_mirror_kick(fixture->mirror);
    while (find_sent(fixture, "GET", "/api/v1/ticket/1691") == NULL)
        g_main_context_iteration(NULL, TRUE);

    clawt_venture_mirror_leave_ticket(fixture->store, id);
    clawt_task_set_state(task, CLAWT_TASK_CANCELLED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    assert_ref_state(fixture, task, CLAWT_VENTURE_REF_UNBOUND);
    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket/"), ==, 0);
    g_assert_cmpint(json_object_get_int_member(fixture->kept_ticket,
                                               "version"), ==, 4);

    put_back_and_poll(fixture);
    g_assert_cmpuint(count_intakes_of(fixture, 1691), ==, 1);
}

/*
 * The daemon stopped between making the task and answering the call, so
 * nobody will say whether it was handed over.  Failed by the restart, it
 * never was; sent on after all, its start says that it was.
 */
static void
test_delegation_cut_off_by_a_restart(Fixture *fixture, gconstpointer data)
{
    ClawtTaskState state = (ClawtTaskState)GPOINTER_TO_INT(data);
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_PENDING);

    clawt_venture_mirror_name_ticket(fixture->store, clawt_task_get_id(task),
                                     1691);
    fixture->read_body = g_strdup(
        "{\"id\":1691,\"version\":4,\"title\":\"Port the parser\","
        "\"status\":\"todo\",\"external_ref\":\"\"}");
    drain(fixture);
    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket/"), ==, 0);

    move_task_and_drain(fixture, task, state);

    if (state == CLAWT_TASK_RUNNING) {
        g_autofree gchar *status = last_patched_status(
            fixture, "/api/v1/ticket/1691");

        g_assert_cmpstr(status, ==, "in_progress");
        assert_ref_state(fixture, task, "synced");
    } else {
        g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket/"), ==,
                         0);
        assert_ref_state(fixture, task, CLAWT_VENTURE_REF_UNBOUND);
    }
}

/*
 * References a named ticket is never taken from: another host's, a task
 * this store does not know, one linked to another ticket, a note's.
 */
static void
test_named_ticket_of_a_stranger_is_left(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) elsewhere = save_task(fixture, "lead", "scout",
                                               CLAWT_TASK_COMPLETED);
    g_autofree gchar *linked = reference_of(clawt_task_get_id(elsewhere));
    g_autofree gchar *unknown = reference_of("task-01m000000000000000zz");
    g_autofree gchar *note = reference_of("note:5");
    const gchar *refs[] = {
        "clawtilla:another-host:task-01m000000000000000zz", NULL, NULL, NULL
    };
    guint i;

    (void)data;
    drain(fixture);
    refs[1] = linked;
    refs[2] = unknown;
    refs[3] = note;

    for (i = 0; i < G_N_ELEMENTS(refs); i++) {
        g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                              CLAWT_TASK_RUNNING);

        bind_named_ticket(fixture, task, 1700 + i);
        g_free(fixture->read_body);
        fixture->read_body = g_strdup_printf(
            "{\"id\":%u,\"version\":4,\"title\":\"T\",\"status\":\"done\","
            "\"external_ref\":\"%s\"}", 1700 + i, refs[i]);
        drain(fixture);
        assert_ref_state(fixture, task, CLAWT_VENTURE_REF_UNBOUND);
    }

    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket/17"), ==, 0);
}

/*
 * An inferred result nobody reviewed is written `review`, and that is its
 * ending: a ticket put back to todo after it is work again.  Compared
 * with `done`, the ending never counted as written.
 */
static void
test_intake_retakes_ticket_after_an_inferred_result(Fixture *fixture,
                                                    gconstpointer data)
{
    (void)data;
    fixture->inferred = TRUE;
    g_assert_cmpuint(intakes_of_ticket_put_back_after_its_task_reached(
                         fixture, CLAWT_TASK_COMPLETED), ==, 2);
}

static void
test_intake_skips_ticket_whose_task_is_still_open(Fixture *fixture,
                                                  gconstpointer data)
{
    (void)data;
    g_assert_cmpuint(intakes_of_ticket_put_back_after_its_task_reached(
                         fixture, CLAWT_TASK_RUNNING), ==, 1);
}

/*
 * VENTURE #844, case 1: a ticket put back to todo after its task ended,
 * with the reference the mirror wrote still on it, is work again -- as
 * one whose reference was cleared is (VENTURE #487).  Before, intake
 * skipped every referenced row without a word, and the person waited on
 * a todo ticket nobody would take.
 */
static void
test_intake_retakes_ticket_reopened_with_its_reference(Fixture *fixture,
                                                       gconstpointer data)
{
    (void)data;
    g_assert_cmpuint(intakes_of_ticket_put_back(fixture, CLAWT_TASK_COMPLETED,
                                                TRUE, TRUE, 0), ==, 2);
}

/* The same ticket while its task is still going: held, not taken again. */
static void
test_intake_skips_referenced_ticket_whose_task_is_open(Fixture *fixture,
                                                       gconstpointer data)
{
    (void)data;
    g_assert_cmpuint(intakes_of_ticket_put_back(fixture, CLAWT_TASK_RUNNING,
                                                TRUE, TRUE, 0), ==, 1);
}

/*
 * A task that finished before the mirror wrote its ending leaves its
 * ticket todo in VENTURE, exactly like a ticket a person put back.  Taking
 * it then would do finished work twice: intake waits until the ending is
 * written, with the reference kept and with it cleared.
 */
static void
test_intake_waits_for_the_tasks_ending_to_be_written(Fixture *fixture,
                                                     gconstpointer data)
{
    (void)data;
    g_assert_cmpuint(intakes_of_ticket_put_back(fixture, CLAWT_TASK_COMPLETED,
                                                TRUE, FALSE, 0), ==, 1);
}

static void
test_intake_waits_for_the_ending_with_the_reference_cleared(
    Fixture *fixture, gconstpointer data)
{
    (void)data;
    g_assert_cmpuint(intakes_of_ticket_put_back(fixture, CLAWT_TASK_COMPLETED,
                                                FALSE, FALSE, 0), ==, 1);
}

/*
 * VENTURE #844, case 1 behind a backlog: ten of the agent's pending
 * tasks hold todo tickets with this host's reference, older than the one
 * put back.  The read of our own references pages past them.
 */
static void
test_intake_retakes_reopened_ticket_behind_ten_pending_ones(
    Fixture *fixture, gconstpointer data)
{
    (void)data;
    g_assert_cmpuint(intakes_of_ticket_put_back(fixture, CLAWT_TASK_COMPLETED,
                                                TRUE, TRUE, 10), ==, 2);
}

/*
 * VENTURE #844, case 2: an unreferenced todo ticket is read however many
 * older referenced ones its assignee has.  Intake asked for ten by id and
 * dropped referenced rows after the page came back, so ten older ones --
 * another system's or another host's here -- hid it for good.
 */
static void
test_intake_takes_unreferenced_ticket_behind_ten_referenced_ones(
    Fixture *fixture, gconstpointer data)
{
    g_autoptr(GString) rows = g_string_new("[");
    guint i;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);

    for (i = 0; i < 10; i++)
        g_string_append_printf(rows,
            "{\"id\":%u,\"version\":1,\"title\":\"Elsewhere\","
            " \"status\":\"todo\",\"external_ref\":\"%s\"},",
            20 + i, (i % 2 == 0) ? "jira:ABC-1" : "clawtilla:elsewhere:t");

    g_string_append(rows,
        "{\"id\":40,\"version\":1,\"title\":\"Mine\",\"status\":\"todo\","
        " \"external_ref\":\"\"}]");
    fixture->assigned = g_string_free(g_steal_pointer(&rows), FALSE);

    poll(fixture);
    g_assert_cmpuint(count_intakes_of(fixture, 40), ==, 1);
    for (i = 0; i < 10; i++)
        g_assert_cmpuint(count_intakes_of(fixture, 20 + i), ==, 0);

    /* the unreferenced read names it: VENTURE does the filtering */
    g_assert_nonnull(find_sent(fixture, "GET",
        "/api/v1/ticket?assignee=scout-bot&status=todo&kind=internal"
        "&external_ref=&order=id"));
}

/* Without intake on for the account, nothing is taken in. */
static void
test_no_intake_without_the_switch(Fixture *fixture, gconstpointer data)
{
    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    fixture->assigned = g_strdup(
        "[{\"id\":30,\"version\":1,\"title\":\"Do X\",\"status\":\"todo\"}]");

    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 0);
    g_assert_null(find_sent(fixture, "GET", "/api/v1/ticket?assignee="));
}

/* A note that came from VENTURE is never mirrored back as a comment. */
static void
test_venture_notes_not_echoed(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);

    (void)data;
    drain(fixture);
    clawt_task_store_add_note(fixture->store, clawt_task_get_id(task),
                              "venture:alice", "comment", "why?", NULL);
    drain(fixture);
    g_assert_null(find_sent(fixture, "POST", "/api/v1/ticket_comment"));
}

/* ── External runs (0.45.0) ──────────────────────────────────────── */

/* A cost func's answer, waiting to be given from an idle. */
typedef struct {
    ClawtVentureMirrorCostReply reply;
    gpointer                    reply_data;
    gint64                      micros;
} CostAnswer;

static gboolean
on_cost_answer(gpointer data)
{
    CostAnswer *answer = data;

    answer->reply(answer->micros, answer->reply_data);
    g_free(answer);
    return G_SOURCE_REMOVE;
}

/* $0.42, answered later from the main loop, as a real read is. */
static void
fake_cost(ClawtVentureMirror *mirror, const gchar *task_id,
          ClawtVentureMirrorCostReply reply, gpointer reply_data,
          gpointer data)
{
    CostAnswer *answer = g_new0(CostAnswer, 1);

    (void)mirror;
    (void)task_id;
    (void)data;

    answer->reply = reply;
    answer->reply_data = reply_data;
    answer->micros = 420000;
    g_idle_add(on_cost_answer, answer);
}

/* A cost func that holds its answer until the test gives it. */
typedef struct {
    guint                       asked;
    ClawtVentureMirrorCostReply reply;
    gpointer                    reply_data;
} HeldCost;

static void
held_cost(ClawtVentureMirror *mirror, const gchar *task_id,
          ClawtVentureMirrorCostReply reply, gpointer reply_data,
          gpointer data)
{
    HeldCost *held = data;

    (void)mirror;
    (void)task_id;

    held->asked++;
    held->reply = reply;
    held->reply_data = reply_data;
}

/* Runs the loop until @held has been asked, or a few seconds pass. */
static void
wait_for_cost_question(HeldCost *held)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    while (held->asked == 0 && g_get_monotonic_time() < deadline)
        g_main_context_iteration(NULL, FALSE);
}

/*
 * A task that ran is one VENTURE run: opened by the assignee once it
 * started, closed with its state, cost (with its currency) and branch
 * once it finished -- and only once each.
 */
static void
test_a_run_is_opened_and_closed(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_PENDING);
    g_autoptr(JsonNode) start = NULL;
    g_autoptr(JsonNode) finish = NULL;
    Sent *sent;

    (void)data;
    clawt_venture_mirror_set_cost_func(fixture->mirror, fake_cost, NULL, NULL);

    drain(fixture);
    g_assert_null(find_sent(fixture, "POST", "/api/v1/runs/external"));

    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    sent = find_sent(fixture, "POST", "/api/v1/runs/external");
    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-scout");
    g_assert_cmpint(json_object_get_int_member(body_of(sent, &start),
                                               "ticket_id"), ==, 1);

    clawt_task_set_result(task, "Fixed.");
    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    sent = find_sent(fixture, "PATCH", "/api/v1/runs/external/70");
    g_assert_nonnull(sent);
    g_assert_cmpstr(json_object_get_string_member(body_of(sent, &finish),
                                                  "state"), ==, "succeeded");
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(finish), "cost"), ==, "0.420000 USD");

    /* saved again: neither is sent again */
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);
    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/runs/external"),
                     ==, 1);
    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/runs/external/"),
                     ==, 1);
}

/* @count bytes of "a", then characters of three bytes each. */
static gchar *
straddling(guint count)
{
    g_autoptr(GString) text = g_string_new(NULL);
    guint i;

    for (i = 0; i < count; i++)
        g_string_append_c(text, 'a');
    for (i = 0; i < 100; i++)
        g_string_append(text, "\xe2\x82\xac");

    return g_string_free(g_steal_pointer(&text), FALSE);
}

/*
 * Long text is cut to its limit between characters.  Half of one is not
 * JSON, so the server refused the whole request, and the same bytes were
 * refused again on every retry.
 */
static void
test_a_cut_lands_between_characters(Fixture *fixture, gconstpointer data)
{
    g_autofree gchar *prompt = straddling(8191);
    g_autofree gchar *note = straddling(16383);
    g_autofree gchar *result = straddling(499);
    g_autoptr(ClawtTask) task = clawt_task_new("lead", "scout", prompt);
    gboolean summed = FALSE;
    guint i;

    (void)data;
    clawt_venture_mirror_set_cost_func(fixture->mirror, fake_cost, NULL, NULL);
    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);
    g_assert_cmpint(clawt_task_store_add_note(fixture->store,
        clawt_task_get_id(task), "scout", "comment", note, NULL), >, 0);
    clawt_task_set_result(task, result);
    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    g_assert_nonnull(find_sent(fixture, "POST", "/api/v1/ticket_comment"));

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (sent->body == NULL)
            continue;
        if (!g_utf8_validate(sent->body, -1, NULL))
            g_error("%s %s is not UTF-8", sent->method, sent->url);
        if (strstr(sent->body, "\"summary\"") != NULL)
            summed = TRUE;
    }

    g_assert_true(summed);
}

/*
 * A budget that says no is said once and not asked again; the ticket
 * itself is still kept current.
 */
static void
test_a_refused_run_is_not_retried(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);

    (void)data;
    fixture->budget_refuses = TRUE;
    clawt_venture_mirror_set_cost_func(fixture->mirror, fake_cost, NULL, NULL);
    drain(fixture);
    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/runs/external"),
                     ==, 1);

    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/runs/external"),
                     ==, 1);
    g_assert_null(find_sent(fixture, "PATCH", "/api/v1/runs/external/"));
    g_assert_nonnull(find_sent(fixture, "PATCH", "/api/v1/ticket/1"));
}

/*
 * The cost is read off the main loop now (every agent's ledgers and
 * their reset archives), so it arrives later than the step that asks.
 * The run stays open until it does: nothing is closed with a guess, the
 * mirror holds its one job meanwhile so a second save of the finished
 * task cannot close the same run, and once the answer is in the run is
 * closed exactly once, with that figure.
 */
static void
test_a_run_waits_for_its_cost(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autoptr(JsonNode) finish = NULL;
    HeldCost held = { 0 };
    Sent *sent;
    guint i;

    (void)data;
    clawt_venture_mirror_set_cost_func(fixture->mirror, held_cost, &held,
                                       NULL);
    drain(fixture);
    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/runs/external"),
                     ==, 1);
    g_assert_cmpuint(held.asked, ==, 0);

    clawt_task_set_result(task, "Fixed.");
    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    clawt_venture_mirror_kick(fixture->mirror);
    wait_for_cost_question(&held);
    g_assert_cmpuint(held.asked, ==, 1);

    /* Asked, not answered: the run is still open, the mirror busy. */
    g_assert_true(clawt_venture_mirror_is_busy(fixture->mirror));
    g_assert_null(find_sent(fixture, "PATCH", "/api/v1/runs/external/"));

    /* Saved again while the read is out: no second question, no close. */
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    clawt_venture_mirror_kick(fixture->mirror);
    for (i = 0; i < 50; i++)
        g_main_context_iteration(NULL, FALSE);
    g_assert_cmpuint(held.asked, ==, 1);
    g_assert_null(find_sent(fixture, "PATCH", "/api/v1/runs/external/"));

    held.reply(1234567, held.reply_data);
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/runs/external/"),
                     ==, 1);
    sent = find_sent(fixture, "PATCH", "/api/v1/runs/external/70");
    g_assert_nonnull(sent);
    g_assert_cmpstr(json_object_get_string_member(body_of(sent, &finish),
                                                  "cost"), ==, "1.234567 USD");
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(finish), "state"), ==, "succeeded");

    /* The queued second save went through without closing it again. */
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);
    g_assert_cmpuint(held.asked, ==, 1);
    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/runs/external/"),
                     ==, 1);
}

/* Without a cost function, no runs at all. */
static void
test_no_runs_without_cost(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);

    (void)data;
    (void)task;
    drain(fixture);
    g_assert_null(find_sent(fixture, "POST", "/api/v1/runs/external"));
}

/* ── Links, the operator's account, milestones and goals (0.46.0) ── */

static void
fake_context(ClawtVentureMirror *mirror, const gchar *task_id,
             ClawtTask *task, gint64 *milestone_id, gint64 *goal_id,
             gpointer data)
{
    (void)mirror;
    (void)task;
    (void)task_id;
    (void)data;
    *milestone_id = 5;
    *goal_id = 6;
}

/*
 * A task with a checkout puts its branch on the ticket, once, as the
 * assignee, against the repository the ticket was filed for.
 */
static void
test_branch_is_linked_once(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = clawt_task_new("lead", "scout", "Fix it");
    g_autoptr(JsonNode) link = NULL;
    Sent *sent;
    JsonObject *o;

    (void)data;
    clawt_task_set_checkout(task, "/srv/site", "/w/tasks/x", "clawtilla/x",
                            "abc123", CLAWT_CHECKOUT_WORKTREE);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    sent = find_sent(fixture, "POST", "/api/v1/ticket_link");
    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-scout");
    o = body_of(sent, &link);
    g_assert_cmpstr(json_object_get_string_member(o, "branch"), ==,
                    "clawtilla/x");
    g_assert_cmpstr(json_object_get_string_member(o, "origin"), ==, "venture");
    g_assert_cmpint(json_object_get_int_member(o, "repo_id"), ==, 7);

    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);
    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket_link"), ==, 1);
}

/*
 * The operator's own account files the operator's tasks, and any task
 * whose agents have no account -- which without it are not mirrored.
 */
static void
test_service_account_files_what_no_agent_can(Fixture *fixture,
                                             gconstpointer data)
{
    g_autoptr(ClawtTask) theirs = NULL;
    g_autoptr(ClawtTask) nobodys = NULL;
    guint i;
    guint by_service = 0;

    (void)data;
    clawt_venture_mirror_set_account(fixture->mirror, "user", "books",
                                     "http://v.test", "t-svc");

    theirs = save_task(fixture, "user", "scout", CLAWT_TASK_PENDING);
    nobodys = save_task(fixture, "user", "nobody", CLAWT_TASK_PENDING);
    drain(fixture);

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_strcmp0(sent->method, "POST") == 0 &&
            g_strcmp0(sent->url, "/api/v1/ticket") == 0) {
            g_assert_cmpstr(sent->token, ==, "t-svc");
            by_service++;
        }
    }

    g_assert_cmpuint(by_service, ==, 2);
}

/* A new ticket is filed under its project's milestone and goal. */
static void
test_filed_under_milestone_and_goal(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(JsonNode) create = NULL;
    JsonObject *o;

    (void)data;
    clawt_venture_mirror_set_context_func(fixture->mirror, fake_context,
                                          NULL, NULL);
    task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);

    o = body_of(find_sent(fixture, "POST", "/api/v1/ticket"), &create);
    g_assert_cmpint(json_object_get_int_member(o, "milestone_id"), ==, 5);
    g_assert_cmpint(json_object_get_int_member(o, "goal_id"), ==, 6);
}

static void
on_context_changed(ClawtVentureMirror *mirror, gpointer data)
{
    (void)mirror;
    (*(guint *)data)++;
}

/*
 * The milestone and goal are read once a day into tasks.db, said once
 * when they changed, and shown as one line.
 */
static void
test_context_is_read_and_said(Fixture *fixture, gconstpointer data)
{
    const gint64 milestones[] = { 5 };
    const gint64 goals[] = { 6 };
    g_autofree gchar *line = NULL;
    guint changed = 0;

    (void)data;
    g_signal_connect(fixture->mirror, "context-changed",
                     G_CALLBACK(on_context_changed), &changed);
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    clawt_venture_mirror_set_context_ids(fixture->mirror, milestones, 1,
                                         goals, 1);

    poll(fixture);
    g_assert_cmpuint(changed, ==, 1);
    g_assert_nonnull(find_sent(fixture, "GET", "/api/v1/milestone/5"));
    g_assert_nonnull(find_sent(fixture, "GET", "/api/v1/goal/6"));

    line = clawt_venture_mirror_context_line(fixture->store, 5, 6);
    g_assert_cmpstr(line, ==, "milestone *Beta*, due 2026-12-01 (open); "
                    "goal *Ship titles*: 4 of 12 titles");

    /* within the day: not read again */
    poll(fixture);
    g_assert_cmpuint(count_sent(fixture, "GET", "/api/v1/milestone/5"), ==, 1);
    g_assert_cmpuint(changed, ==, 1);
}

/* ── Pull requests (0.48.0) ──────────────────────────────────────── */

/* Every forge's spelling of a pull or merge request, and what is not one. */
static void
test_finds_pull_requests(void)
{
    static const struct {
        const gchar *text;
        const gchar *url;
        gint64       number;
    } cases[] = {
        { "Opened https://github.com/acme/site/pull/42 for review.",
          "https://github.com/acme/site/pull/42", 42 },
        { "PR: https://git.example.test/acme/site/pulls/7",
          "https://git.example.test/acme/site/pulls/7", 7 },
        { "MR (https://gitlab.com/acme/site/-/merge_requests/1234)",
          "https://gitlab.com/acme/site/-/merge_requests/1234", 1234 },
        { "Committed on clawtilla/x; no pull request opened.", NULL, 0 },
        { "See https://github.com/acme/site/issues/9", NULL, 0 },
        { NULL, NULL, 0 },
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        gint64 number = -1;
        g_autofree gchar *url = clawt_venture_mirror_find_pull_request(
            cases[i].text, &number);

        g_assert_cmpstr(url, ==, cases[i].url);
        g_assert_cmpint(number, ==, cases[i].number);
    }
}

/*
 * A task whose result names the pull request it opened: the branch's
 * link gets its number and URL, and the run its number -- once.
 */
static void
test_pull_request_is_linked(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = clawt_task_new("lead", "scout", "Fix it");
    g_autoptr(JsonNode) patch = NULL;
    g_autoptr(JsonNode) finish = NULL;
    Sent *sent;

    (void)data;
    clawt_venture_mirror_set_cost_func(fixture->mirror, fake_cost, NULL, NULL);
    clawt_task_set_checkout(task, "/srv/site", "/w/tasks/x", "clawtilla/x",
                            "abc123", CLAWT_CHECKOUT_WORKTREE);
    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);
    g_assert_null(find_sent(fixture, "PATCH", "/api/v1/ticket_link/"));

    clawt_task_set_result(task, "Done: https://forge.test/acme/site/pulls/12");
    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    sent = find_sent(fixture, "PATCH", "/api/v1/ticket_link/90");
    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-scout");
    g_assert_cmpint(json_object_get_int_member(body_of(sent, &patch),
                                               "pull_request_number"), ==, 12);
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(patch), "pull_request_url"), ==,
        "https://forge.test/acme/site/pulls/12");

    sent = find_sent(fixture, "PATCH", "/api/v1/runs/external/70");
    g_assert_nonnull(sent);
    g_assert_cmpint(json_object_get_int_member(body_of(sent, &finish),
                                               "pull_request_number"), ==, 12);

    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);
    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/ticket_link/"),
                     ==, 1);
}

/* ── Accounts, as the plan names them ────────────────────────────── */

/*
 * A handoff moves the ticket with the work: the new owner's account
 * writes it, assigned to the new owner's VENTURE user.
 */
static void
test_handoff_reassigns_the_ticket(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autoptr(JsonNode) patch = NULL;
    Sent *sent = NULL;
    guint i;

    (void)data;
    drain(fixture);

    g_assert_true(clawt_task_transfer_owner(task, "lead"));
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *s = g_ptr_array_index(fixture->sent, i);

        if (g_strcmp0(s->method, "PATCH") == 0 &&
            g_strcmp0(s->url, "/api/v1/ticket/1") == 0)
            sent = s;
    }

    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-lead");
    g_assert_cmpstr(json_object_get_string_member(body_of(sent, &patch),
                                                  "assignee"), ==, "lead-bot");
}

/* One agent's refused token stops its own tasks, and nobody else's. */
static void
test_a_refused_token_stops_only_its_own(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) theirs = NULL;
    g_autoptr(ClawtTask) ours = NULL;
    g_autoptr(JsonNode) dead = NULL;
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    clawt_venture_mirror_set_account(fixture->mirror, "rogue", "books-rogue",
                                     "http://v.test", "t-bad");

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*refused rogue's token*");
    theirs = save_task(fixture, "rogue", "rogue", CLAWT_TASK_PENDING);
    ours = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);
    g_test_assert_expected_messages();

    dead = clawt_venture_mirror_describe(fixture->store,
                                         clawt_task_get_id(theirs), NULL);
    g_assert_cmpstr(json_object_get_string_member(json_node_get_object(dead),
                                                  "state"), ==, "dead");

    ref = clawt_task_store_venture_ref(fixture->store, clawt_task_get_id(ours));
    g_assert_nonnull(ref);
    g_assert_cmpstr(ref->state, ==, "synced");
}

/*
 * A token whose role stages its writes -- a viewer, answered 202 -- is a
 * configuration error, named, not retried.
 */
static void
test_a_viewer_token_is_flagged(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(JsonNode) dead = NULL;
    const gchar *reason;

    (void)data;
    clawt_venture_mirror_set_account(fixture->mirror, "watcher",
                                     "books-watcher", "http://v.test",
                                     "t-viewer");

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*stages its writes*");
    task = save_task(fixture, "watcher", "watcher", CLAWT_TASK_PENDING);
    drain(fixture);
    g_test_assert_expected_messages();

    dead = clawt_venture_mirror_describe(fixture->store,
                                         clawt_task_get_id(task), NULL);
    reason = json_object_get_string_member(json_node_get_object(dead),
                                           "reason");
    g_assert_nonnull(strstr(reason, "watcher"));
    g_assert_nonnull(strstr(reason, "editor membership"));
    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==, 1);
}

/* A reviewer's verdict is written with the reviewer's own token. */
static void
test_review_is_written_by_the_reviewer(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_REVIEW);
    Sent *sent;

    (void)data;
    drain(fixture);

    clawt_task_store_add_note(fixture->store, clawt_task_get_id(task), "lead",
                              "review", "Changes: add a test.", NULL);
    drain(fixture);

    sent = find_sent(fixture, "POST", "/api/v1/ticket_comment");
    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-lead");
}

/* The record link: the organization switch, the bare page, the base. */
static void
test_record_url(void)
{
    g_autofree gchar *a = clawt_venture_record_url("https://v.example",
                                                   "ticket", 12, 2);
    g_autofree gchar *b = clawt_venture_record_url("https://v.example",
                                                   "ticket", 12, 0);
    g_autofree gchar *c = clawt_venture_record_url("https://v.example/",
                                                   "ticket", 12, 2);
    g_autofree gchar *d = clawt_venture_record_url("https://v.example/",
                                                   "ticket", 12, -1);

    g_assert_cmpstr(a, ==,
                    "https://v.example/entity/2?back=%2Fe%2Fticket%2F12");
    g_assert_cmpstr(b, ==, "https://v.example/e/ticket/12");
    g_assert_cmpstr(c, ==, a);
    g_assert_cmpstr(d, ==, b);
}

/* A created ticket in another organization: the link carries it. */
static void
test_created_ticket_link_carries_its_organization(Fixture *fixture,
                                                  gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_PENDING);
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    fixture->create_org = 2;
    drain(fixture);

    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(task));
    g_assert_nonnull(ref);
    g_assert_cmpint(ref->organization_id, ==, 2);
    g_assert_cmpstr(ref->url, ==,
                    "http://v.test/entity/2?back=%2Fe%2Fticket%2F1");
}

/* An intake ticket in organization 2: stored ref and body url agree. */
static void
test_intake_link_carries_the_organization(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    fixture->assigned = g_strdup(
        "[{\"id\":40,\"version\":1,\"title\":\"Other org\","
        "  \"organization_id\":2,\"status\":\"todo\"}]");

    poll(fixture);
    g_assert_cmpstr(fixture->intake_url, ==,
                    "http://v.test/entity/2?back=%2Fe%2Fticket%2F40");

    /* and it holds after the outbox has written the ticket back */
    drain(fixture);
    ref = clawt_task_store_venture_ref(fixture->store, fixture->intake_task);
    g_assert_nonnull(ref);
    g_assert_cmpint(ref->organization_id, ==, 2);
    g_assert_cmpstr(ref->url, ==, fixture->intake_url);
}

/* How many PATCHes to a ticket carried a title member. */
static guint
patches_with_title(Fixture *fixture, const gchar *path, guint *patches)
{
    guint with = 0;
    guint i;

    *patches = 0;

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);
        g_autoptr(JsonNode) holder = NULL;

        if (g_strcmp0(sent->method, "PATCH") != 0 ||
            g_strcmp0(sent->url, path) != 0)
            continue;

        (*patches)++;
        if (json_object_has_member(body_of(sent, &holder), "title"))
            with++;
    }

    return with;
}

/* A ticket taken in keeps its title: never written, however often. */
static void
test_intake_title_is_never_written(Fixture *fixture, gconstpointer data)
{
    g_autofree gchar *long_title = g_strnfill(130, 'w');
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(JsonNode) holder = NULL;
    Sent *sent;
    guint patches = 0;

    (void)data;
    fixture->name_intake = TRUE;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    fixture->assigned = g_strdup_printf(
        "[{\"id\":50,\"version\":2,\"title\":\"%s\","
        "  \"status\":\"todo\"}]", long_title);

    poll(fixture);

    /* the first update: reference, status and assignee -- not the title */
    sent = find_sent(fixture, "PATCH", "/api/v1/ticket/50");
    g_assert_nonnull(sent);
    g_assert_false(json_object_has_member(body_of(sent, &holder), "title"));
    g_assert_true(json_object_has_member(json_node_get_object(holder),
                                         "external_ref"));

    /* a second update, on the task's next move: still not */
    task = clawt_task_store_get(fixture->store, fixture->intake_task);
    g_assert_nonnull(task);
    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    g_assert_cmpuint(patches_with_title(fixture, "/api/v1/ticket/50",
                                        &patches), ==, 0);
    g_assert_cmpuint(patches, >=, 2);
}

/* A ticket the mirror filed still has its title kept current. */
static void
test_outbound_title_is_still_written(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_PENDING);
    g_autoptr(JsonNode) holder = NULL;
    Sent *sent;

    (void)data;
    drain(fixture);

    clawt_task_set_title(task, "A better title");
    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    sent = find_sent(fixture, "PATCH", "/api/v1/ticket/1");
    g_assert_nonnull(sent);
    g_assert_cmpstr(json_object_get_string_member(body_of(sent, &holder),
                                                  "title"), ==,
                    "A better title");
}

/*
 * A ref stored before intake wrote `_intake`: a receipt of the ticket as
 * it was, with no `_repo`.  It is still an intake ticket.
 */
static void
test_old_intake_ref_is_recognised(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "user", "scout",
                                          CLAWT_TASK_PENDING);
    ClawtVentureRef ref = { 0 };
    g_autoptr(JsonNode) holder = NULL;
    Sent *sent;

    (void)data;
    ref.task_id = (gchar *)clawt_task_get_id(task);
    ref.instance = (gchar *)"books-scout";
    ref.ticket_id = 60;
    ref.version = 1;
    ref.snapshot = (gchar *)"{\"title\":\"Theirs\",\"status\":\"todo\","
                            "\"assignee\":\"scout-bot\"}";
    ref.state = (gchar *)"synced";
    g_assert_true(clawt_task_store_put_venture_ref(fixture->store, &ref,
                                                   NULL));

    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    sent = find_sent(fixture, "PATCH", "/api/v1/ticket/60");
    g_assert_nonnull(sent);
    g_assert_false(json_object_has_member(body_of(sent, &holder), "title"));
    g_assert_cmpstr(json_object_get_string_member(json_node_get_object(holder),
                                                  "status"), ==,
                    "in_progress");
}

/* ── Every organization the token reaches ────────────────────────── */

/*
 * VENTURE answers a list without organization_id from the token's
 * default organization only, so whoami's memberships are what the
 * reverse poll and adoption have to name.  The fake answers the same way.
 */

/* A todo ticket in each organization the account is in becomes a task. */
static void
test_intake_reads_every_organization(Fixture *fixture, gconstpointer data)
{
    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    fixture->memberships = g_strdup(TWO_ORGANIZATIONS);
    fixture->assigned = g_strdup(
        "[{\"id\":30,\"version\":1,\"title\":\"Do X\",\"status\":\"todo\","
        "  \"organization_id\":1}]");
    fixture->assigned_2 = g_strdup(
        "[{\"id\":40,\"version\":1,\"title\":\"At home\",\"status\":\"todo\","
        "  \"organization_id\":2}]");

    poll(fixture);

    g_assert_true(inbound_has(fixture, "intake 30 scout Do X from lead"));
    g_assert_true(inbound_has(fixture, "intake 40 scout At home"));
    g_assert_cmpuint(fixture->inbound->len, ==, 2);
    g_assert_nonnull(find_sent(fixture, "GET",
        "/api/v1/ticket?assignee=scout-bot&status=todo&kind=internal"
        "&external_ref=&order=id&limit=10&organization_id=2"));

    /* taken in once, whichever organization it came from */
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 2);
}

/*
 * Without memberships in whoami, the lists are asked once each, as they
 * always were, and name no organization: the unreferenced tickets, then
 * those carrying this host's reference (VENTURE #844).
 */
static void
test_intake_without_memberships_asks_once(Fixture *fixture,
                                          gconstpointer data)
{
    guint i;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    fixture->assigned = g_strdup(
        "[{\"id\":30,\"version\":1,\"title\":\"Do X\",\"status\":\"todo\"}]");

    poll(fixture);

    g_assert_true(inbound_has(fixture, "intake 30 scout Do X from lead"));
    g_assert_cmpuint(count_sent(fixture, "GET",
        "/api/v1/ticket?assignee=scout-bot&status=todo&kind=internal"
        "&external_ref=&"), ==, 1);
    g_assert_cmpuint(count_sent(fixture, "GET",
        "/api/v1/ticket?assignee=scout-bot&status=todo&kind=internal"
        "&external_ref__like="), ==, 1);
    g_assert_cmpuint(count_sent(fixture, "GET",
        "/api/v1/ticket?assignee=scout-bot"), ==, 2);

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_str_has_prefix(sent->url, "/api/v1/ticket?assignee="))
            g_assert_null(strstr(sent->url, "organization_id"));
    }
}

/* Ten an hour is the agent's, not ten an hour in each organization. */
static void
test_intake_cap_spans_organizations(Fixture *fixture, gconstpointer data)
{
    g_autoptr(GString) first = g_string_new("[");
    guint i;

    (void)data;
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    fixture->memberships = g_strdup(TWO_ORGANIZATIONS);

    /* nine in the first, two in the second: the eleventh waits */
    for (i = 0; i < 9; i++)
        g_string_append_printf(first,
            "%s{\"id\":%u,\"version\":1,\"title\":\"T%u\",\"status\":\"todo\"}",
            i > 0 ? "," : "", 100 + i, i);
    g_string_append(first, "]");
    fixture->assigned = g_string_free(g_steal_pointer(&first), FALSE);
    fixture->assigned_2 = g_strdup(
        "[{\"id\":200,\"version\":1,\"title\":\"H0\",\"status\":\"todo\"},"
        " {\"id\":201,\"version\":1,\"title\":\"H1\",\"status\":\"todo\"}]");

    poll(fixture);

    g_assert_cmpuint(fixture->inbound->len, ==, 10);
    g_assert_true(inbound_has(fixture, "intake 200 scout H0"));
    g_assert_false(inbound_has(fixture, "intake 201 scout H1"));
}

/* A person cancelling a ticket in the second organization is heard. */
static void
test_changes_read_in_every_organization(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autofree gchar *line = g_strdup_printf("cancel %s",
                                             clawt_task_get_id(task));

    (void)data;
    fixture->create_org = 2;
    fixture->memberships = g_strdup(TWO_ORGANIZATIONS);
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);

    fixture->changed_2 = changed_ticket(clawt_task_get_id(task), 2,
                                        "cancelled");
    poll(fixture);

    g_assert_true(inbound_has(fixture, line));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/* A person's comment on a ticket in the second organization is heard. */
static void
test_comments_read_in_every_organization(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autofree gchar *line = g_strdup_printf("comment %s alice: why?",
                                             clawt_task_get_id(task));

    (void)data;
    fixture->create_org = 2;
    fixture->memberships = g_strdup(TWO_ORGANIZATIONS);
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);

    /* the first pass only finds where each organization is up to */
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 0);

    fixture->comments_2 = g_strdup(
        "[{\"id\":6,\"ticket_id\":1,\"author\":\"alice\",\"body\":\"why?\"}]");
    poll(fixture);

    g_assert_true(inbound_has(fixture, line));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/*
 * An organization read for the first time is read as a first pass is,
 * whatever the account's cursor from before says: changes from a day
 * back, comments from a baseline -- never a replay from that cursor,
 * which only ever said where the default organization was up to.
 */
static void
test_a_new_organization_starts_from_its_own_baseline(Fixture *fixture,
                                                     gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    Sent *changes = NULL;
    guint i;

    (void)data;
    fixture->create_org = 2;
    fixture->memberships = g_strdup(TWO_ORGANIZATIONS);
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     FALSE);
    drain(fixture);

    /* what an earlier version kept: the default organization, quiet */
    clawt_task_store_put_venture_cursor(fixture->store,
                                        "http://v.test|scout|comments", "0");
    clawt_task_store_put_venture_cursor(fixture->store,
                                        "http://v.test|scout|changes",
                                        "2026-11-26T10:00:00Z");
    fixture->comments_2 = g_strdup(
        "[{\"id\":4,\"ticket_id\":1,\"author\":\"alice\",\"body\":\"old\"}]");
    poll(fixture);

    /* nothing replayed: a baseline, in the second organization too */
    g_assert_cmpuint(fixture->inbound->len, ==, 0);
    g_assert_null(find_sent(fixture, "GET",
        "/api/v1/ticket_comment?ticket_id__in=1&id__gt=0"));

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_str_has_prefix(sent->url, "/api/v1/ticket?external_ref__like=") &&
            g_strcmp0(sent->token, "t-scout") == 0 &&
            strstr(sent->url, "organization_id=2") != NULL)
            changes = sent;
    }

    g_assert_nonnull(changes);
    g_assert_null(strstr(changes->url, "2026-11-26T10%3A00%3A00Z"));
    g_assert_null(strstr(changes->url, "2026-11-26T10:00:00Z"));
}

/* A ticket filed in its repository's organization is adopted from there. */
static void
test_adoption_reads_the_tickets_organization(Fixture *fixture,
                                             gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    fixture->create_conflicts = 1;
    fixture->adopt_org = 3;    /* the known repository's, from resolve */

    task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);

    g_assert_nonnull(find_sent(fixture, "GET",
                               "/api/v1/ticket?external_ref=clawtilla"));
    g_assert_nonnull(strstr(find_sent(fixture, "GET",
        "/api/v1/ticket?external_ref=clawtilla")->url, "&organization_id=3"));

    ref = clawt_task_store_venture_ref(fixture->store, clawt_task_get_id(task));
    g_assert_nonnull(ref);
    g_assert_cmpint(ref->ticket_id, ==, 42);
    g_assert_cmpstr(ref->state, !=, "dead");
}

/* And a comment already made is found in its ticket's organization. */
static void
test_comment_adoption_reads_the_tickets_organization(Fixture *fixture,
                                                     gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    gint64 note;

    (void)data;
    fixture->create_org = 3;
    drain(fixture);

    fixture->comment_conflicts = 1;
    fixture->adopt_org = 3;
    note = clawt_task_store_add_note(fixture->store, clawt_task_get_id(task),
                                     "scout", "result", "Fixed.", NULL);
    drain(fixture);

    g_assert_nonnull(strstr(find_sent(fixture, "GET",
        "/api/v1/ticket_comment?external_ref=")->url, "&organization_id=3"));
    g_assert_cmpint(clawt_task_store_venture_comment(fixture->store, note),
                    ==, 77);
}

/* ── Tickets for a team ──────────────────────────────────────────── */

/*
 * lead (user 11), scout (12) and helper (13), every one with intake on,
 * and a team ticket waiting in the default organization -- nobody's and
 * no other system's written null, as VENTURE answers a ticket never
 * given either.  The team's
 * memberships name all three, a person who is no fleet agent (user 40)
 * and an old, inactive membership of helper's beside its active one.
 */
static void
team_setup(Fixture *fixture)
{
    clawt_venture_mirror_set_account(fixture->mirror, "helper", "books-helper",
                                     "http://v.test", "t-helper");
    clawt_venture_mirror_set_inbound(fixture->mirror, &recorder, fixture,
                                     TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "lead", TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "scout", TRUE);
    clawt_venture_mirror_set_account_intake(fixture->mirror, "helper", TRUE);
    fixture->team_members = g_strdup(
        "{\"records\":["
        "{\"id\":1,\"team_id\":7,\"user_id\":40,\"active\":true},"
        "{\"id\":2,\"team_id\":7,\"user_id\":12,\"active\":true},"
        "{\"id\":3,\"team_id\":7,\"user_id\":13,\"active\":false},"
        "{\"id\":4,\"team_id\":7,\"user_id\":11,\"active\":true},"
        "{\"id\":5,\"team_id\":7,\"user_id\":13,\"active\":true}],"
        "\"count\":5,\"total\":5}");
    fixture->team_tickets = g_strdup(
        "{\"records\":[{\"id\":50,\"version\":2,\"title\":\"Team work\","
        "\"description\":\"d\",\"status\":\"todo\",\"kind\":\"internal\","
        "\"team_id\":7,\"assignee\":null,\"external_ref\":null,"
        "\"organization_id\":1}],\"count\":1,\"total\":1}");
}

static void
set_open(Fixture *fixture, const gchar *agent, gint n)
{
    g_hash_table_insert(fixture->open_tasks, g_strdup(agent),
                        GINT_TO_POINTER(n));
}

/*
 * A member that leads a clawtilla team takes the team's ticket, however
 * busy it is; the team's tickets are read once a pass per organization,
 * not once per account.
 */
static void
test_team_ticket_goes_to_the_lead(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    fixture->leads = g_strdup("lead");
    set_open(fixture, "lead", 5);

    poll(fixture);

    g_assert_true(inbound_has(fixture, "intake 50 lead Team work"));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
    /* the fleet's teams first, then only their tickets -- once */
    g_assert_cmpuint(count_sent(fixture, "GET",
        "/api/v1/team_membership?user_id__in="), ==, 1);
    g_assert_nonnull(strstr(find_sent(fixture, "GET",
        "/api/v1/team_membership?user_id__in=")->url, "&active=true&"));
    g_assert_cmpuint(count_sent(fixture, "GET",
        "/api/v1/ticket?team_id=7&assignee=&external_ref=&status=todo"
        "&kind=internal&id__gt=0&order=id&limit=10"), ==, 1);
}

/*
 * A team ticket put back to todo after its task finished is taken in
 * again, as an agent's own ticket is (VENTURE #487).  Team intake asked
 * whether any task named the ticket, and a ref is kept after its task
 * finishes, so the ticket was skipped for ever (VENTURE #829).  A task
 * still open keeps it skipped.
 */
static guint
team_intakes_after_its_task_reached(Fixture *fixture, ClawtTaskState state)
{
    g_autoptr(ClawtTask) task = NULL;
    guint intakes = 0;
    guint i;

    team_setup(fixture);
    fixture->leads = g_strdup("lead");

    poll(fixture);
    g_assert_true(inbound_has(fixture, "intake 50 lead Team work"));

    task = clawt_task_store_get(fixture->store, fixture->intake_task);
    g_assert_nonnull(task);
    clawt_task_set_state(task, state);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    poll(fixture);

    for (i = 0; i < fixture->inbound->len; i++)
        if (g_str_has_prefix(g_ptr_array_index(fixture->inbound, i),
                             "intake 50 "))
            intakes++;

    return intakes;
}

static void
test_team_ticket_retaken_after_its_task_completed(Fixture *fixture,
                                                  gconstpointer data)
{
    (void)data;
    g_assert_cmpuint(team_intakes_after_its_task_reached(
                         fixture, CLAWT_TASK_COMPLETED), ==, 2);
}

static void
test_team_ticket_skipped_while_its_task_is_open(Fixture *fixture,
                                                gconstpointer data)
{
    (void)data;
    g_assert_cmpuint(team_intakes_after_its_task_reached(
                         fixture, CLAWT_TASK_RUNNING), ==, 1);
}

/*
 * No member leads: the one with the fewest open tasks takes it.  A
 * member who is no fleet agent counts for nothing.
 */
static void
test_team_ticket_goes_to_the_least_busy(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    set_open(fixture, "lead", 4);
    set_open(fixture, "scout", 1);
    set_open(fixture, "helper", 2);

    poll(fixture);
    g_assert_true(inbound_has(fixture, "intake 50 scout Team work"));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/*
 * A membership that is not active makes nobody a member, even should
 * VENTURE answer it: helper, idle, has only an inactive one.
 */
static void
test_team_inactive_member_is_not_chosen(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    g_free(fixture->team_members);
    fixture->team_members = g_strdup(
        "[{\"id\":2,\"team_id\":7,\"user_id\":12,\"active\":true},"
        " {\"id\":3,\"team_id\":7,\"user_id\":13,\"active\":false}]");
    set_open(fixture, "scout", 5);

    poll(fixture);
    g_assert_true(inbound_has(fixture, "intake 50 scout Team work"));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/* A tie goes to the first by agent id. */
static void
test_team_tie_goes_to_the_first_by_id(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    set_open(fixture, "lead", 1);
    set_open(fixture, "scout", 1);
    set_open(fixture, "helper", 1);

    poll(fixture);
    g_assert_true(inbound_has(fixture, "intake 50 helper Team work"));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/*
 * Whoever took it is written back as the ticket's assignee, with its own
 * token -- so people see who has it, and the next pass leaves it alone.
 */
static void
test_team_assignee_is_written_back(Fixture *fixture, gconstpointer data)
{
    g_autoptr(JsonNode) patch = NULL;
    JsonObject *o;
    Sent *sent;

    (void)data;
    team_setup(fixture);
    set_open(fixture, "lead", 3);
    set_open(fixture, "scout", 3);

    poll(fixture);
    g_assert_true(inbound_has(fixture, "intake 50 helper Team work"));

    sent = find_sent(fixture, "PATCH", "/api/v1/ticket/50");
    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-helper");
    o = body_of(sent, &patch);
    g_assert_cmpstr(json_object_get_string_member(o, "assignee"), ==,
                    "helper-bot");
    g_assert_cmpint(json_object_get_int_member(o, "version"), ==, 2);
    g_assert_nonnull(g_strrstr(json_object_get_string_member(o,
                                                             "external_ref"),
                               "clawtilla:"));
    /* never its title: the author's, as on any ticket taken in */
    g_assert_false(json_object_has_member(o, "title"));

    /* VENTURE still lists it (as it would, before the write lands) */
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/* The same ten an hour: a team ticket counts against whoever takes it. */
static void
test_team_cap_is_held(Fixture *fixture, gconstpointer data)
{
    g_autoptr(GString) rows = g_string_new("[");
    guint i;

    (void)data;
    team_setup(fixture);
    /* helper and scout; scout is far busier, so helper is chosen */
    g_free(fixture->team_members);
    fixture->team_members = g_strdup(
        "[{\"id\":2,\"team_id\":7,\"user_id\":12,\"active\":true},"
        " {\"id\":5,\"team_id\":7,\"user_id\":13,\"active\":true}]");
    set_open(fixture, "scout", 100);

    for (i = 0; i < 11; i++)
        g_string_append_printf(rows,
            "%s{\"id\":%u,\"version\":1,\"title\":\"T%u\",\"status\":\"todo\","
            "\"team_id\":7,\"assignee\":null}", i > 0 ? "," : "", 300 + i, i);
    g_string_append(rows, "]");
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_string_free(g_steal_pointer(&rows), FALSE);

    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 10);
    g_assert_true(inbound_has(fixture, "intake 309 helper T9"));
    /* the eleventh waits for helper's next hour: not passed to scout */
    g_assert_false(inbound_has(fixture, "intake 310 helper T10"));
    g_assert_false(inbound_has(fixture, "intake 310 scout T10"));
}

/* A team in the second organization is read there, and its ticket taken. */
static void
test_team_in_the_second_organization(Fixture *fixture, gconstpointer data)
{
    Sent *members;

    (void)data;
    team_setup(fixture);
    fixture->memberships = g_strdup(TWO_ORGANIZATIONS);
    g_free(fixture->team_tickets);
    fixture->team_tickets = NULL;
    fixture->team_tickets_2 = g_strdup(
        "[{\"id\":60,\"version\":1,\"title\":\"At home\",\"status\":\"todo\","
        "\"team_id\":7,\"assignee\":\"\",\"organization_id\":2}]");
    set_open(fixture, "lead", 2);
    set_open(fixture, "helper", 2);

    poll(fixture);
    g_assert_true(inbound_has(fixture, "intake 60 scout At home"));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
    g_assert_nonnull(find_sent(fixture, "GET",
        "/api/v1/ticket?team_id=7&assignee=&external_ref=&status=todo"
        "&kind=internal&id__gt=0&order=id&limit=10&organization_id=2"));
    members = NULL;
    {
        guint i;

        for (i = 0; i < fixture->sent->len; i++) {
            Sent *sent = g_ptr_array_index(fixture->sent, i);

            if (g_str_has_prefix(sent->url,
                                 "/api/v1/team_membership?user_id__in=") &&
                strstr(sent->url, "organization_id=2") != NULL)
                members = sent;
        }
    }
    g_assert_nonnull(members);
}

/*
 * An agent that put the ticket in the team through its own VENTURE
 * account handed it over: a delegation from that agent, held to the loop
 * limits, as an assignment through VENTURE is.
 */
static void
test_team_handed_over_by_an_agent(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_strdup(
        "[{\"id\":51,\"version\":1,\"title\":\"Passed on\",\"status\":\"todo\","
        "\"team_id\":7,\"assignee\":\"\"}]");
    fixture->leads = g_strdup("lead");

    poll(fixture);
    g_assert_true(inbound_has(fixture, "intake 51 lead Passed on from scout"));
}

/* No member that is a fleet agent, or somebody has it: left alone. */
static void
test_team_ticket_nobody_can_take(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    g_free(fixture->team_members);
    fixture->team_members = g_strdup(
        "[{\"id\":1,\"team_id\":7,\"user_id\":40,\"active\":true}]");
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_strdup(
        "[{\"id\":52,\"version\":1,\"title\":\"People only\","
        "\"status\":\"todo\",\"team_id\":7,\"assignee\":\"\"}]");

    poll(fixture);
    /* the memberships were read; no team has an agent, so no tickets */
    g_assert_nonnull(find_sent(fixture, "GET",
                               "/api/v1/team_membership?user_id__in="));
    g_assert_null(find_sent(fixture, "GET", "/api/v1/ticket?team_id="));
    g_assert_cmpuint(fixture->inbound->len, ==, 0);
    g_assert_null(find_sent(fixture, "PATCH", "/api/v1/ticket/52"));
}

/* In a team of agents, a ticket somebody already has is theirs. */
static void
test_team_ticket_somebody_has(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_strdup(
        "[{\"id\":53,\"version\":1,\"title\":\"Somebody has it\","
        "\"status\":\"todo\",\"team_id\":7,\"assignee\":\"alice\"},"
        " {\"id\":54,\"version\":1,\"title\":\"Free\","
        "\"status\":\"todo\",\"team_id\":7,\"assignee\":null}]");

    poll(fixture);
    g_assert_true(inbound_has(fixture, "intake 54 helper Free"));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
    g_assert_null(find_sent(fixture, "PATCH", "/api/v1/ticket/53"));
}

/*
 * A lead that gave the ticket to its own team is left out of the choice:
 * another member takes it, as the lead's delegation, held to the loop
 * limits.  Without that the lead -- who always wins -- would take back
 * every ticket it handed its team.
 */
static void
test_team_given_to_its_own_team(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_strdup(
        "[{\"id\":51,\"version\":1,\"title\":\"Passed on\","
        "\"status\":\"todo\",\"team_id\":7,\"assignee\":\"\"}]");
    fixture->leads = g_strdup("scout");   /* scout set the team, and leads */

    poll(fixture);
    /* lead and helper remain, neither leads, both idle: helper by id */
    g_assert_true(inbound_has(fixture, "intake 51 helper Passed on from scout"));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/*
 * ...and when it is the team's only agent member, nobody else can take
 * it: it stays with the one that filed it, as a hand-over to itself,
 * which the daemon makes, links and fails with the reason
 * (/daemon/venture-intake-handed-to-itself).
 */
static void
test_team_given_to_its_own_team_alone(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    g_free(fixture->team_members);
    fixture->team_members = g_strdup(
        "[{\"id\":1,\"team_id\":7,\"user_id\":40,\"active\":true},"
        " {\"id\":2,\"team_id\":7,\"user_id\":12,\"active\":true}]");
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_strdup(
        "[{\"id\":51,\"version\":1,\"title\":\"Passed on\","
        "\"status\":\"todo\",\"team_id\":7,\"assignee\":\"\"}]");
    fixture->leads = g_strdup("scout");

    poll(fixture);
    g_assert_true(inbound_has(fixture, "intake 51 scout Passed on from scout"));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/* A person gave the ticket to the team: operator work, and the lead takes it. */
static void
test_team_given_by_a_person_goes_to_the_lead(Fixture *fixture,
                                             gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    fixture->leads = g_strdup("scout");

    poll(fixture);
    /* ticket 50's timeline: alice made it; no agent handed it over */
    g_assert_true(inbound_has(fixture, "intake 50 scout Team work"));
    g_assert_cmpuint(fixture->inbound->len, ==, 1);
}

/* More than a page of team tickets: the next page is read too. */
static void
test_team_tickets_are_paged(Fixture *fixture, gconstpointer data)
{
    g_autoptr(GString) rows = g_string_new("[");
    guint i;

    (void)data;
    team_setup(fixture);
    for (i = 0; i < 12; i++)
        g_string_append_printf(rows,
            "%s{\"id\":%u,\"version\":1,\"title\":\"P%u\","
            "\"status\":\"todo\",\"team_id\":7,\"assignee\":null}",
            i > 0 ? "," : "", 400 + i, i);
    g_string_append(rows, "]");
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_string_free(g_steal_pointer(&rows), FALSE);

    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 12);
    g_assert_nonnull(find_sent(fixture, "GET",
        "/api/v1/ticket?team_id=7&assignee=&external_ref=&status=todo"
        "&kind=internal&id__gt=409&order=id&limit=10"));
}

/*
 * Tickets already linked to tasks are left out of the list once seen
 * there: their assignee may never be written, and a hundred of them
 * would otherwise fill every page ahead of the rest.  The list is still
 * read from the start each pass.
 */
static void
test_team_linked_tickets_are_left_out(Fixture *fixture, gconstpointer data)
{
    g_autoptr(GString) rows = g_string_new("[");
    guint i;

    (void)data;
    team_setup(fixture);
    g_free(fixture->team_members);
    fixture->team_members = g_strdup(
        "[{\"id\":5,\"team_id\":7,\"user_id\":13,\"active\":true}]");
    for (i = 0; i < 12; i++)
        g_string_append_printf(rows,
            "%s{\"id\":%u,\"version\":1,\"title\":\"L%u\","
            "\"status\":\"todo\",\"team_id\":7,\"assignee\":null}",
            i > 0 ? "," : "", 500 + i, i);
    g_string_append(rows, "]");
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_string_free(g_steal_pointer(&rows), FALSE);

    /* ten taken (the cap), two held back */
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 10);

    /* VENTURE still lists all twelve: seen linked, then left out */
    poll(fixture);
    poll(fixture);
    g_assert_cmpuint(count_sent(fixture, "GET",
        "/api/v1/ticket?team_id=7&assignee=&external_ref=&status=todo"
        "&kind=internal&id__gt=0&"), ==, 3);
    g_assert_nonnull(find_sent(fixture, "GET",
        "/api/v1/ticket?team_id=7&assignee=&external_ref=&status=todo"
        "&kind=internal&id__gt=0&id__not_in=500,501,502,503,504,505,506,"
        "507,508,509&order=id&limit=10"));
    g_assert_cmpuint(fixture->inbound->len, ==, 10);
}

/*
 * An old ticket given to the team after newer ones were taken -- a low
 * id behind them -- is still read and taken.
 */
static void
test_team_ticket_given_late_is_taken(Fixture *fixture, gconstpointer data)
{
    (void)data;
    team_setup(fixture);
    set_open(fixture, "lead", 100);
    set_open(fixture, "scout", 100);
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_strdup(
        "[{\"id\":500,\"version\":1,\"title\":\"N0\",\"status\":\"todo\","
        "\"team_id\":7,\"assignee\":null},"
        " {\"id\":501,\"version\":1,\"title\":\"N1\",\"status\":\"todo\","
        "\"team_id\":7,\"assignee\":null}]");

    poll(fixture);
    poll(fixture);
    g_assert_cmpuint(fixture->inbound->len, ==, 2);

    /* a person triages an old ticket into the team; 500 and 501 linger */
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_strdup(
        "[{\"id\":120,\"version\":4,\"title\":\"Old one\",\"status\":\"todo\","
        "\"team_id\":7,\"assignee\":null},"
        " {\"id\":500,\"version\":1,\"title\":\"N0\",\"status\":\"todo\","
        "\"team_id\":7,\"assignee\":null},"
        " {\"id\":501,\"version\":1,\"title\":\"N1\",\"status\":\"todo\","
        "\"team_id\":7,\"assignee\":null}]");
    poll(fixture);

    g_assert_true(inbound_has(fixture, "intake 120 helper Old one"));
    g_assert_cmpuint(fixture->inbound->len, ==, 3);
}

/*
 * One team's backlog held back by its agent's cap does not hold back
 * another team: each team is read on its own, and a capped one stops.
 */
static void
test_team_capped_does_not_hold_another(Fixture *fixture, gconstpointer data)
{
    g_autoptr(GString) rows = g_string_new("[");
    guint i;

    (void)data;
    team_setup(fixture);
    g_free(fixture->team_members);
    fixture->team_members = g_strdup(
        "[{\"id\":5,\"team_id\":7,\"user_id\":13,\"active\":true},"
        " {\"id\":6,\"team_id\":9,\"user_id\":12,\"active\":true}]");

    /* team 7: far more than the pages a pass reads; team 9: one, newer */
    for (i = 0; i < 120; i++)
        g_string_append_printf(rows,
            "{\"id\":%u,\"version\":1,\"title\":\"B%u\",\"status\":\"todo\","
            "\"team_id\":7,\"assignee\":null},", 1 + i, i);
    g_string_append(rows,
        "{\"id\":1000,\"version\":1,\"title\":\"Other team\","
        "\"status\":\"todo\",\"team_id\":9,\"assignee\":null}]");
    g_free(fixture->team_tickets);
    fixture->team_tickets = g_string_free(g_steal_pointer(&rows), FALSE);

    poll(fixture);

    g_assert_true(inbound_has(fixture, "intake 1000 scout Other team"));
    g_assert_cmpuint(fixture->inbound->len, ==, 11);

    /*
     * Each team is read with a member's own token -- one VENTURE lets
     * see the team's tickets whatever its role -- and a ticket's timeline
     * with the taker's: helper reads the organization, but team 9 is
     * scout's.
     */
    {
        Sent *list = find_sent(fixture, "GET", "/api/v1/ticket?team_id=9&");
        Sent *timeline = find_sent(fixture, "GET",
                                   "/api/v1/activity/ticket/1000");

        g_assert_nonnull(list);
        g_assert_cmpstr(list->token, ==, "t-scout");
        g_assert_nonnull(timeline);
        g_assert_cmpstr(timeline->token, ==, "t-scout");
        g_assert_cmpstr(find_sent(fixture, "GET",
            "/api/v1/team_membership?user_id__in=")->token, ==, "t-helper");
    }
    /* team 7 stopped at its cap: two pages, not ten */
    g_assert_cmpuint(count_sent(fixture, "GET", "/api/v1/ticket?team_id=7&"),
                     ==, 2);
}

/* ── A 404 is confirmed before it is believed (VENTURE #30) ──────── */

/*
 * A task filed (ticket @n, in the repository's organization 3) and then
 * moved to running, so the next drain PATCHes its ticket as scout.
 */
static ClawtTask *
filed_then_running(Fixture *fixture)
{
    ClawtTask *task = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);

    drain(fixture);
    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));

    return task;
}

/* Every row waiting out a backoff made due now, as if it had passed. */
static void
make_due(Fixture *fixture)
{
    g_autoptr(GPtrArray) rows = clawt_task_store_outbox_due(fixture->store,
        G_MAXINT32, 100, NULL);
    guint i;

    g_assert_nonnull(rows);
    for (i = 0; i < rows->len; i++) {
        ClawtVentureOutboxRow *row = g_ptr_array_index(rows, i);

        g_assert_true(clawt_task_store_outbox_retry(fixture->store, row->id,
                                                    row->attempts, 0, NULL));
    }
}

/* The one mirror warning, which must hold every one of @needles. */
static gboolean
warned(Fixture *fixture, const gchar *const *needles)
{
    g_auto(GStrv) warnings = clawt_venture_mirror_warnings(fixture->mirror);
    guint i;

    g_assert_nonnull(warnings);
    g_assert_cmpuint(g_strv_length(warnings), ==, 1);

    for (i = 0; needles[i] != NULL; i++)
        if (strstr(warnings[0], needles[i]) == NULL) {
            g_test_message("no '%s' in: %s", needles[i], warnings[0]);
            return FALSE;
        }

    return TRUE;
}

static guint
warning_count(Fixture *fixture)
{
    g_auto(GStrv) warnings = clawt_venture_mirror_warnings(fixture->mirror);

    return g_strv_length(warnings);
}

/* The task's row is still queued, never given up on, and its ref kept. */
static void
assert_kept(Fixture *fixture, ClawtTask *task, const gchar *reason)
{
    g_autoptr(ClawtVentureRef) ref = clawt_task_store_venture_ref(
        fixture->store, clawt_task_get_id(task));
    g_autofree gchar *last_error = NULL;
    guint queued = 0;
    guint dead = 0;

    clawt_task_store_outbox_state(fixture->store, clawt_task_get_id(task),
                                  &queued, &dead, &last_error);
    g_assert_cmpuint(queued, ==, 1);
    g_assert_cmpuint(dead, ==, 0);
    g_assert_cmpstr(ref->state, ==, "synced");
    g_assert_nonnull(last_error);
    g_assert_nonnull(strstr(last_error, reason));
}

/*
 * PATCH 404, but the same token reads the ticket back: whatever VENTURE
 * meant, the ticket is not gone.  The task is kept, the write retried,
 * and the operator told.
 */
static void
test_404_that_reads_back_is_kept(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = filed_then_running(fixture);
    static const gchar *const needles[] = {
        "scout's update", "organization 3", "#1", NULL
    };

    (void)data;
    fixture->patch_status = 404;
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "GET", "/api/v1/ticket/1"), ==, 1);
    g_assert_cmpstr(find_sent(fixture, "GET", "/api/v1/ticket/1")->token, ==,
                    "t-scout");
    assert_kept(fixture, task, "reads back");
    g_assert_true(warned(fixture, needles));
}

/*
 * The VENTURE #30 case: the token was minted before scout's user joined
 * organization 3, so the PATCH and the read-back both say 404 -- and
 * whoami, asked afresh, lists only organization 2.  Kept, and the Fleet
 * page names the agent, the organization and the fix.
 */
static void
test_404_in_an_unreached_organization_is_kept(Fixture *fixture,
                                              gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(JsonNode) described = NULL;
    static const gchar *const needles[] = {
        "scout's VENTURE token cannot reach organization 3",
        "Re-mint scout's VENTURE token",
        "clawtilla connector key books-scout",
        "add its user scout-bot to organization 3",
        "#1", NULL
    };
    guint whoami;

    (void)data;
    fixture->memberships = g_strdup("[{\"organization_id\":2,"
                                    "\"organization\":\"Other\","
                                    "\"role\":\"editor\"}]");
    task = filed_then_running(fixture);
    whoami = count_sent(fixture, "GET", "/api/v1/whoami");

    fixture->patch_status = 404;
    fixture->read_status = 404;
    drain(fixture);

    g_assert_cmpuint(count_sent(fixture, "GET", "/api/v1/ticket/1"), ==, 1);
    /* what the token reaches, asked again rather than remembered */
    g_assert_cmpuint(count_sent(fixture, "GET", "/api/v1/whoami"), ==,
                     whoami + 1);
    assert_kept(fixture, task, "cannot reach organization 3");
    g_assert_true(warned(fixture, needles));

    described = clawt_venture_mirror_describe(fixture->store,
                                              clawt_task_get_id(task), NULL);
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(described), "state"), ==, "queued");
}

/*
 * The organization is reached and the ticket still 404s: it really is
 * gone, and the task is given up on exactly as before.
 */
static void
test_404_in_a_reached_organization_is_dropped(Fixture *fixture,
                                              gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    fixture->memberships = g_strdup("[{\"organization_id\":3,"
                                    "\"organization\":\"Acme\","
                                    "\"role\":\"editor\"}]");
    task = filed_then_running(fixture);

    fixture->patch_status = 404;
    fixture->read_status = 404;
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*the ticket was deleted in VENTURE*");
    drain(fixture);
    g_test_assert_expected_messages();

    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(task));
    g_assert_cmpstr(ref->state, ==, "dead");
    g_assert_cmpstr(ref->reason, ==, "the ticket was deleted in VENTURE");
    g_assert_cmpuint(warning_count(fixture), ==, 0);
}

/* The keys of the POSTs to @path so far, which must number @n. */
static GPtrArray *
keys_of(Fixture *fixture, const gchar *path, guint n)
{
    GPtrArray *keys = g_ptr_array_new();
    guint i;

    for (i = 0; i < fixture->sent->len; i++) {
        Sent *sent = g_ptr_array_index(fixture->sent, i);

        if (g_strcmp0(sent->method, "POST") == 0 &&
            g_strcmp0(sent->url, path) == 0)
            g_ptr_array_add(keys, sent->key);
    }

    g_assert_cmpuint(keys->len, ==, n);
    return keys;
}

/*
 * A run or a branch link whose answer was lost is sent again with the key
 * the first one had, so VENTURE can answer with the record it already
 * made; without one it made a second.
 */
static void
test_a_lost_create_is_retried_with_its_key(Fixture *fixture,
                                           gconstpointer data)
{
    static const gchar *const paths[] = {
        "/api/v1/ticket_link", "/api/v1/runs/external"
    };
    g_autoptr(ClawtTask) task = clawt_task_new("lead", "scout", "Fix it");
    guint i;

    (void)data;
    clawt_venture_mirror_set_cost_func(fixture->mirror, fake_cost, NULL, NULL);
    clawt_task_set_checkout(task, "/srv/site", "/w/tasks/x", "clawtilla/x",
                            "abc123", CLAWT_CHECKOUT_WORKTREE);
    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));

    for (i = 0; i < G_N_ELEMENTS(paths); i++) {
        fixture->lose_create = paths[i];
        drain(fixture);
        make_due(fixture);
    }
    drain(fixture);

    for (i = 0; i < G_N_ELEMENTS(paths); i++) {
        g_autoptr(GPtrArray) keys = keys_of(fixture, paths[i], 2);

        g_assert_nonnull(g_ptr_array_index(keys, 0));
        g_assert_nonnull(strstr(g_ptr_array_index(keys, 0),
                                clawt_task_get_id(task)));
        g_assert_cmpstr(g_ptr_array_index(keys, 0), ==,
                        g_ptr_array_index(keys, 1));
    }
}

/*
 * A ticket deleted in VENTURE stays the task's ticket: later changes file
 * no second one and leave the reason alone, and one that is restored is
 * kept current again.
 */
static void
test_a_deleted_ticket_is_not_filed_again(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = filed_then_running(fixture);
    static const ClawtTaskState later[] = {
        CLAWT_TASK_BLOCKED, CLAWT_TASK_RUNNING, CLAWT_TASK_COMPLETED
    };
    g_autoptr(ClawtVentureRef) back = NULL;
    guint i;

    (void)data;
    fixture->patch_status = 404;
    fixture->read_status = 404;
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*the ticket was deleted in VENTURE*");
    drain(fixture);
    g_test_assert_expected_messages();

    for (i = 0; i < G_N_ELEMENTS(later); i++) {
        g_autoptr(ClawtVentureRef) ref = NULL;

        clawt_task_set_state(task, later[i]);
        g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
        drain(fixture);

        ref = clawt_task_store_venture_ref(fixture->store,
                                           clawt_task_get_id(task));
        g_assert_cmpstr(ref->state, ==, "dead");
        g_assert_cmpstr(ref->reason, ==, "the ticket was deleted in VENTURE");
        g_assert_cmpint(ref->ticket_id, ==, 1);
        g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==, 1);
    }

    fixture->patch_status = 0;
    fixture->read_status = 0;
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    drain(fixture);

    back = clawt_task_store_venture_ref(fixture->store,
                                        clawt_task_get_id(task));
    g_assert_cmpstr(back->state, ==, "synced");
    g_assert_cmpint(back->ticket_id, ==, 1);
    g_assert_cmpint(back->version, ==, 9);
    g_assert_cmpuint(count_sent(fixture, "POST", "/api/v1/ticket"), ==, 1);
}

/*
 * A VENTURE whose whoami names no memberships cannot say what a token
 * reaches, so a 404 confirmed by the read-back is believed, as before.
 */
static void
test_404_without_memberships_is_dropped(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = filed_then_running(fixture);
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    fixture->patch_status = 404;
    fixture->read_status = 404;
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*the ticket was deleted in VENTURE*");
    drain(fixture);
    g_test_assert_expected_messages();

    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(task));
    g_assert_cmpstr(ref->state, ==, "dead");
    g_assert_cmpuint(warning_count(fixture), ==, 0);
}

/* Soft-deleted and still served: gone all the same. */
static void
test_404_soft_deleted_is_dropped(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = filed_then_running(fixture);
    g_autoptr(ClawtVentureRef) ref = NULL;

    (void)data;
    fixture->patch_status = 404;
    fixture->read_body = g_strdup("{\"id\":1,\"version\":3,"
                                  "\"organization_id\":3,"
                                  "\"deleted_at\":\"2026-11-27T10:00:00Z\"}");
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*the ticket was deleted in VENTURE*");
    drain(fixture);
    g_test_assert_expected_messages();

    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(task));
    g_assert_cmpstr(ref->state, ==, "dead");
    g_assert_cmpuint(warning_count(fixture), ==, 0);
}

/*
 * A 403 to a write is VENTURE's install-wide role gate: kept, retried and
 * explained -- and once the role is fixed and a write lands, the warning
 * goes.
 */
static void
test_403_is_warned_until_a_write_lands(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = filed_then_running(fixture);
    g_autoptr(ClawtVentureRef) ref = NULL;
    static const gchar *const needles[] = {
        "VENTURE refused scout's write (updating the ticket)",
        "requires the editor role", "install-wide", "scout-bot", NULL
    };
    guint queued = 7;

    (void)data;
    fixture->patch_status = 403;
    drain(fixture);

    assert_kept(fixture, task, "install-wide role gate");
    g_assert_true(warned(fixture, needles));

    fixture->patch_status = 0;
    make_due(fixture);
    drain(fixture);

    g_assert_cmpuint(warning_count(fixture), ==, 0);
    clawt_task_store_outbox_state(fixture->store, clawt_task_get_id(task),
                                  &queued, NULL, NULL);
    g_assert_cmpuint(queued, ==, 0);
    ref = clawt_task_store_venture_ref(fixture->store,
                                       clawt_task_get_id(task));
    g_assert_cmpstr(ref->state, ==, "synced");
}

/*
 * The token re-minted (or the membership added): the kept write goes
 * through on its retry, and the warning with it.
 */
static void
test_unreached_warning_clears_after_a_write(Fixture *fixture,
                                            gconstpointer data)
{
    g_autoptr(ClawtTask) task = NULL;
    guint queued = 7;

    (void)data;
    fixture->memberships = g_strdup("[{\"organization_id\":2}]");
    task = filed_then_running(fixture);

    fixture->patch_status = 404;
    fixture->read_status = 404;
    drain(fixture);
    g_assert_cmpuint(warning_count(fixture), ==, 1);

    fixture->patch_status = 0;
    fixture->read_status = 0;
    make_due(fixture);
    drain(fixture);

    g_assert_cmpuint(warning_count(fixture), ==, 0);
    clawt_task_store_outbox_state(fixture->store, clawt_task_get_id(task),
                                  &queued, NULL, NULL);
    g_assert_cmpuint(queued, ==, 0);
}

/*
 * Every ticket in an organization the token lost 404s at once: one
 * read-back per ticket, one whoami for all of them, one warning naming
 * them all -- and their retries inside the hold ask nothing again.
 */
static void
test_many_404s_confirm_once_each(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) one = NULL;
    g_autoptr(ClawtTask) two = NULL;
    g_autoptr(ClawtTask) three = NULL;
    static const gchar *const needles[] = {
        "cannot reach organization 3", "#1", "#2", "#3", NULL
    };
    guint whoami;
    gint64 i;

    (void)data;
    fixture->memberships = g_strdup("[{\"organization_id\":2}]");
    one = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    two = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    three = save_task(fixture, "lead", "scout", CLAWT_TASK_PENDING);
    drain(fixture);
    whoami = count_sent(fixture, "GET", "/api/v1/whoami");

    clawt_task_set_state(one, CLAWT_TASK_RUNNING);
    clawt_task_set_state(two, CLAWT_TASK_RUNNING);
    clawt_task_set_state(three, CLAWT_TASK_RUNNING);
    g_assert_true(clawt_task_store_save(fixture->store, one, NULL, NULL));
    g_assert_true(clawt_task_store_save(fixture->store, two, NULL, NULL));
    g_assert_true(clawt_task_store_save(fixture->store, three, NULL, NULL));

    fixture->patch_status = 404;
    fixture->read_status = 404;
    drain(fixture);

    for (i = 1; i <= 3; i++) {
        g_autofree gchar *path = g_strdup_printf(
            "/api/v1/ticket/%" G_GINT64_FORMAT, i);

        g_assert_cmpuint(count_sent(fixture, "PATCH", path), ==, 1);
        g_assert_cmpuint(count_sent(fixture, "GET", path), ==, 1);
    }
    g_assert_cmpuint(count_sent(fixture, "GET", "/api/v1/whoami"), ==,
                     whoami + 1);
    g_assert_true(warned(fixture, needles));
    assert_kept(fixture, one, "cannot reach");
    assert_kept(fixture, two, "cannot reach");
    assert_kept(fixture, three, "cannot reach");

    /* retried inside the hold: the PATCH again, and nothing else */
    make_due(fixture);
    drain(fixture);

    for (i = 1; i <= 3; i++) {
        g_autofree gchar *path = g_strdup_printf(
            "/api/v1/ticket/%" G_GINT64_FORMAT, i);

        g_assert_cmpuint(count_sent(fixture, "PATCH", path), ==, 2);
        g_assert_cmpuint(count_sent(fixture, "GET", path), ==, 1);
    }
    g_assert_cmpuint(count_sent(fixture, "GET", "/api/v1/whoami"), ==,
                     whoami + 1);
    assert_kept(fixture, one, "found not to be gone");
    g_assert_cmpuint(warning_count(fixture), ==, 1);
}

/* An agent no longer mirroring has nothing left to fix. */
static void
test_warnings_follow_the_accounts(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = filed_then_running(fixture);

    (void)data;
    fixture->patch_status = 403;
    drain(fixture);
    g_assert_cmpuint(warning_count(fixture), ==, 1);

    clawt_venture_mirror_clear_accounts(fixture->mirror);
    g_assert_cmpuint(warning_count(fixture), ==, 0);
}

/*
 * Brings @task to the point where the mirror asks its cost and waits:
 * one job held in flight, the mirror busy, as it is through much of a
 * live fleet's wall time.
 */
static void
hold_a_job(Fixture *fixture, ClawtTask *task, HeldCost *held)
{
    clawt_venture_mirror_set_cost_func(fixture->mirror, held_cost, held,
                                       NULL);
    drain(fixture);
    clawt_task_set_result(task, "Fixed.");
    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_store_save(fixture->store, task, NULL, NULL));
    clawt_venture_mirror_kick(fixture->mirror);
    wait_for_cost_question(held);
    g_assert_cmpuint(held->asked, ==, 1);
    g_assert_true(clawt_venture_mirror_is_busy(fixture->mirror));
}

/*
 * An account sync while a job is in flight changed nothing: the clear
 * kept every account (a job may hold one), and the sync skipped every
 * agent it already knew -- so a rotated token kept the revoked one and
 * a connector turned off kept writing as its agent (VENTURE #873).  The
 * table is emptied now, the held account kept alive aside for the job
 * that holds it.
 */
static void
test_an_account_sync_while_busy_applies(Fixture *fixture, gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    g_autoptr(ClawtTask) later = NULL;
    HeldCost held = { 0 };
    Sent *sent;

    (void)data;
    hold_a_job(fixture, task, &held);

    /* The sync, as the daemon runs it: scout's connector is gone, and
     * lead's token was rotated. */
    clawt_venture_mirror_clear_accounts(fixture->mirror);
    g_assert_false(clawt_venture_mirror_has_account(fixture->mirror, "scout"));
    g_assert_false(clawt_venture_mirror_has_account(fixture->mirror, "lead"));
    clawt_venture_mirror_set_account(fixture->mirror, "lead", "books-lead",
                                     "http://v.test", "t-lead-2");
    g_assert_cmpuint(clawt_venture_mirror_account_count(fixture->mirror), ==,
                     1);

    /* The held job finishes on the account it held (ASan would see a
     * freed one), and then the mirror is idle. */
    held.reply(1, held.reply_data);
    drain(fixture);

    /* What lead writes next goes with the new token. */
    g_ptr_array_set_size(fixture->sent, 0);
    later = save_task(fixture, "scout", "lead", CLAWT_TASK_PENDING);
    drain(fixture);
    sent = find_sent(fixture, "POST", "/api/v1/ticket");
    g_assert_nonnull(sent);
    g_assert_cmpstr(sent->token, ==, "t-lead-2");
}

/*
 * A stop cancelled nothing: a reply arriving after it carried its job's
 * chain on -- more requests -- and kicked a fresh drain, so an
 * in-process stop and start had two mirrors on one outbox (VENTURE #906
 * item 10).  After a stop, an answer is dropped, nothing more is sent,
 * and the row is still due for the next start.
 */
static void
test_a_stopped_mirror_sends_nothing_more(Fixture *fixture,
                                         gconstpointer data)
{
    g_autoptr(ClawtTask) task = save_task(fixture, "lead", "scout",
                                          CLAWT_TASK_RUNNING);
    HeldCost held = { 0 };
    guint before;
    guint i;

    (void)data;
    hold_a_job(fixture, task, &held);
    before = fixture->sent->len;

    clawt_venture_mirror_stop(fixture->mirror);
    held.reply(1, held.reply_data);
    for (i = 0; i < 50; i++)
        g_main_context_iteration(NULL, FALSE);

    g_assert_cmpuint(fixture->sent->len, ==, before);
    g_assert_false(clawt_venture_mirror_is_busy(fixture->mirror));

    /* Started again, the row the stop interrupted is sent once. */
    clawt_venture_mirror_start(fixture->mirror, 3600);
    held.asked = 0;
    clawt_venture_mirror_kick(fixture->mirror);
    wait_for_cost_question(&held);
    g_assert_cmpuint(held.asked, ==, 1);
    held.reply(1, held.reply_data);
    drain(fixture);
    g_assert_cmpuint(count_sent(fixture, "PATCH", "/api/v1/runs/external/"),
                     ==, 1);
    clawt_venture_mirror_stop(fixture->mirror);
}

#define ADD(name, fn) \
    g_test_add("/venture-mirror/" name, Fixture, NULL, fixture_setup, fn, \
               fixture_teardown)
#define ADD_DATA(name, data, fn) \
    g_test_add("/venture-mirror/" name, Fixture, data, fixture_setup, fn, \
               fixture_teardown)

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    ADD("an-account-sync-while-busy-applies",
        test_an_account_sync_while_busy_applies);
    ADD("a-stopped-mirror-sends-nothing-more",
        test_a_stopped_mirror_sends_nothing_more);
    ADD("files-then-updates-as-each-agent",
        test_files_then_updates_as_each_agent);
    ADD("a-cut-lands-between-characters",
        test_a_cut_lands_between_characters);
    ADD("a-row-saved-before-the-read-is-due",
        test_a_row_saved_before_the_read_is_due);
    ADD("unmatched-is-skipped", test_unmatched_is_skipped);
    ADD("no-account-sends-nothing", test_no_account_sends_nothing);
    ADD("refused-token-is-dead-until-retried",
        test_refused_token_is_dead_until_retried);
    ADD("conflict-adopts-the-ticket", test_conflict_adopts_the_ticket);
    ADD("stale-version-is-reread", test_stale_version_is_reread);
    ADD("stalled-tasks-cancel-leaves-a-ticket-intake-gave-to-a-newer-task",
        test_stalled_tasks_cancel_leaves_a_ticket_intake_gave_to_a_newer_task);
    ADD("stalled-tasks-cancel-leaves-a-done-ticket-that-names-a-newer-task",
        test_stalled_tasks_cancel_leaves_a_done_ticket_that_names_a_newer_task);
    ADD("stalled-tasks-cancel-is-written-over-an-edit-to-its-own-ticket",
        test_stalled_tasks_cancel_is_written_over_an_edit_to_its_own_ticket);
    ADD("stalled-tasks-cancel-is-written-to-its-own-ticket",
        test_stalled_tasks_cancel_is_written_to_its_own_ticket);
    ADD_DATA("ticket-gone-on/older-task-cancelled", &afterlife_cancelled,
             test_older_task_writes_nothing_to_a_ticket_gone_on);
    ADD_DATA("ticket-gone-on/older-task-accepted", &afterlife_accepted,
             test_older_task_writes_nothing_to_a_ticket_gone_on);
    ADD_DATA("ticket-gone-on/older-task-retried-then-cancelled",
             &afterlife_retried_then_cancelled,
             test_older_task_writes_nothing_to_a_ticket_gone_on);
    ADD_DATA("ticket-gone-on/older-task-retried-and-done",
             &afterlife_retried_and_done,
             test_older_task_writes_nothing_to_a_ticket_gone_on);
    ADD("ticket-gone-on/cancelled-before-the-newer-tasks-first-write",
        test_cancel_before_the_newer_tasks_first_write);
    ADD("ticket-gone-on/two-linked-tasks-of-an-older-store",
        test_two_linked_tasks_of_an_older_store);
    ADD_DATA("ticket-named-again/older-task-cancelled", &afterlife_cancelled,
             test_second_delegation_takes_a_stalled_tasks_ticket);
    ADD_DATA("ticket-named-again/older-task-accepted", &afterlife_accepted,
             test_second_delegation_takes_a_stalled_tasks_ticket);
    ADD_DATA("ticket-named-again/older-task-retried-then-cancelled",
             &afterlife_retried_then_cancelled,
             test_second_delegation_takes_a_stalled_tasks_ticket);
    ADD("retry-reads-a-skipped-tasks-ticket-again",
        test_retry_reads_a_skipped_tasks_ticket_again);
    ADD("retry-takes-a-ticket-back-after-its-next-task",
        test_retry_takes_a_ticket_back_after_its_next_task);
    ADD("undecided-delegation/has-not-taken-the-ticket",
        test_undecided_delegation_has_not_taken_the_ticket);
    ADD("undecided-delegation/refused-while-the-ticket-is-read",
        test_refusal_while_the_ticket_is_read);
    ADD_DATA("undecided-delegation/failed-by-a-restart",
             GINT_TO_POINTER(CLAWT_TASK_FAILED),
             test_delegation_cut_off_by_a_restart);
    ADD_DATA("undecided-delegation/started-after-a-restart",
             GINT_TO_POINTER(CLAWT_TASK_RUNNING),
             test_delegation_cut_off_by_a_restart);
    ADD("named-ticket-of-a-stranger-is-left",
        test_named_ticket_of_a_stranger_is_left);
    ADD("notes-become-comments", test_notes_become_comments);
    ADD("a-progress-note-survives-a-failed-send",
        test_a_progress_note_survives_a_failed_send);
    ADD("unavailable-backs-off", test_unavailable_backs_off);
    ADD("health-changes-once-each-way", test_health_changes_once_each_way);
    ADD("first-answer-after-start-is-up", test_first_answer_after_start_is_up);
    ADD("unsent-request-is-no-news", test_an_unsent_request_is_no_news);
    ADD("outbox-coalesces-and-keeps-late-changes",
        test_outbox_coalesces_and_keeps_late_changes);
    ADD("no-outbox-without-mirror", test_no_outbox_without_mirror);
    g_test_add_func("/venture-mirror/status-map", test_status_map);
    ADD("cancel-in-venture-cancels-once", test_cancel_in_venture_cancels_once);
    ADD("cancel-in-venture-reaches-a-stalled-task",
        test_cancel_in_venture_reaches_a_stalled_task);
    ADD("done-in-venture-accepts-review", test_done_in_venture_accepts_review);
    ADD("done-in-venture-ends-a-wait", test_done_in_venture_ends_a_wait);
    ADD("a-comment-names-its-party", test_a_comment_names_its_party);
    ADD("comments-come-back", test_comments_come_back);
    ADD("a-comment-is-said-once", test_a_comment_is_said_once);
    ADD("a-later-account-starts-from-when-it-came",
        test_a_later_account_starts_from_when_it_came);
    ADD("named-ticket-is-taken-over", test_named_ticket_is_taken_over);
    ADD("named-ticket-of-another-files-nothing",
        test_named_ticket_of_another_files_nothing);
    ADD("named-ticket-of-a-cancelled-task-is-left",
        test_named_ticket_of_a_cancelled_task_is_left);
    ADD("named-ticket-is-taken-over-after-a-cancelled-task",
        test_named_ticket_of_a_task_that_was_cancelled);
    ADD("named-ticket-is-taken-over-after-a-completed-task",
        test_named_ticket_of_a_task_that_completed);
    ADD("named-ticket-of-an-open-task-is-left",
        test_named_ticket_of_an_open_task_is_left);
    ADD("inferred-completion-leaves-ticket-in-review",
        test_inferred_completion_leaves_ticket_in_review);
    ADD("intake-retakes-ticket-after-an-inferred-result",
        test_intake_retakes_ticket_after_an_inferred_result);
    ADD("intake-once-then-referenced", test_intake_once_then_referenced);
    ADD("intake-retakes-ticket-put-back-after-its-task-completed",
        test_intake_retakes_ticket_put_back_after_its_task_completed);
    ADD("intake-retakes-ticket-reopened-with-its-reference",
        test_intake_retakes_ticket_reopened_with_its_reference);
    ADD("intake-skips-referenced-ticket-whose-task-is-open",
        test_intake_skips_referenced_ticket_whose_task_is_open);
    ADD("intake-waits-for-the-tasks-ending-to-be-written",
        test_intake_waits_for_the_tasks_ending_to_be_written);
    ADD("intake-waits-for-the-ending-with-the-reference-cleared",
        test_intake_waits_for_the_ending_with_the_reference_cleared);
    ADD("intake-retakes-reopened-ticket-behind-ten-pending-ones",
        test_intake_retakes_reopened_ticket_behind_ten_pending_ones);
    ADD("intake-takes-unreferenced-ticket-behind-ten-referenced-ones",
        test_intake_takes_unreferenced_ticket_behind_ten_referenced_ones);
    ADD("intake-skips-ticket-whose-task-is-still-open",
        test_intake_skips_ticket_whose_task_is_still_open);
    ADD("no-intake-without-the-switch", test_no_intake_without_the_switch);
    ADD("venture-notes-not-echoed", test_venture_notes_not_echoed);
    ADD("a-run-is-opened-and-closed", test_a_run_is_opened_and_closed);
    ADD("a-run-waits-for-its-cost", test_a_run_waits_for_its_cost);
    ADD("a-refused-run-is-not-retried", test_a_refused_run_is_not_retried);
    ADD("no-runs-without-cost", test_no_runs_without_cost);
    ADD("branch-is-linked-once", test_branch_is_linked_once);
    ADD("service-account-files-what-no-agent-can",
        test_service_account_files_what_no_agent_can);
    ADD("filed-under-milestone-and-goal", test_filed_under_milestone_and_goal);
    ADD("context-is-read-and-said", test_context_is_read_and_said);
    ADD("pull-request-is-linked", test_pull_request_is_linked);
    ADD("handoff-reassigns-the-ticket", test_handoff_reassigns_the_ticket);
    ADD("a-refused-token-stops-only-its-own",
        test_a_refused_token_stops_only_its_own);
    ADD("a-viewer-token-is-flagged", test_a_viewer_token_is_flagged);
    ADD("review-is-written-by-the-reviewer",
        test_review_is_written_by_the_reviewer);
    ADD("account-learned-once", test_account_learned_once);
    ADD("404-that-reads-back-is-kept", test_404_that_reads_back_is_kept);
    ADD("404-in-an-unreached-organization-is-kept",
        test_404_in_an_unreached_organization_is_kept);
    ADD("404-in-a-reached-organization-is-dropped",
        test_404_in_a_reached_organization_is_dropped);
    ADD("404-without-memberships-is-dropped",
        test_404_without_memberships_is_dropped);
    ADD("404-soft-deleted-is-dropped", test_404_soft_deleted_is_dropped);
    ADD("a-deleted-ticket-is-not-filed-again",
        test_a_deleted_ticket_is_not_filed_again);
    ADD("a-lost-create-is-retried-with-its-key",
        test_a_lost_create_is_retried_with_its_key);
    ADD("403-is-warned-until-a-write-lands",
        test_403_is_warned_until_a_write_lands);
    ADD("unreached-warning-clears-after-a-write",
        test_unreached_warning_clears_after_a_write);
    ADD("many-404s-confirm-once-each", test_many_404s_confirm_once_each);
    ADD("warnings-follow-the-accounts", test_warnings_follow_the_accounts);
    g_test_add_func("/venture-mirror/record-url", test_record_url);
    ADD("created-link-carries-organization",
        test_created_ticket_link_carries_its_organization);
    ADD("intake-link-carries-organization",
        test_intake_link_carries_the_organization);
    ADD("intake-title-is-never-written", test_intake_title_is_never_written);
    ADD("outbound-title-is-still-written",
        test_outbound_title_is_still_written);
    ADD("old-intake-ref-is-recognised", test_old_intake_ref_is_recognised);
    ADD("intake-reads-every-organization",
        test_intake_reads_every_organization);
    ADD("intake-without-memberships-asks-once",
        test_intake_without_memberships_asks_once);
    ADD("intake-cap-spans-organizations",
        test_intake_cap_spans_organizations);
    ADD("changes-read-in-every-organization",
        test_changes_read_in_every_organization);
    ADD("comments-read-in-every-organization",
        test_comments_read_in_every_organization);
    ADD("a-new-organization-starts-from-its-own-baseline",
        test_a_new_organization_starts_from_its_own_baseline);
    ADD("adoption-reads-the-tickets-organization",
        test_adoption_reads_the_tickets_organization);
    ADD("comment-adoption-reads-the-tickets-organization",
        test_comment_adoption_reads_the_tickets_organization);
    ADD("team-ticket-goes-to-the-lead", test_team_ticket_goes_to_the_lead);
    ADD("team-ticket-retaken-after-its-task-completed",
        test_team_ticket_retaken_after_its_task_completed);
    ADD("team-ticket-skipped-while-its-task-is-open",
        test_team_ticket_skipped_while_its_task_is_open);
    ADD("team-inactive-member-is-not-chosen",
        test_team_inactive_member_is_not_chosen);
    ADD("team-ticket-goes-to-the-least-busy",
        test_team_ticket_goes_to_the_least_busy);
    ADD("team-tie-goes-to-the-first-by-id",
        test_team_tie_goes_to_the_first_by_id);
    ADD("team-assignee-is-written-back", test_team_assignee_is_written_back);
    ADD("team-cap-is-held", test_team_cap_is_held);
    ADD("team-in-the-second-organization",
        test_team_in_the_second_organization);
    ADD("team-handed-over-by-an-agent", test_team_handed_over_by_an_agent);
    ADD("team-ticket-nobody-can-take", test_team_ticket_nobody_can_take);
    ADD("team-ticket-somebody-has", test_team_ticket_somebody_has);
    ADD("team-given-to-its-own-team", test_team_given_to_its_own_team);
    ADD("team-given-to-its-own-team-alone",
        test_team_given_to_its_own_team_alone);
    ADD("team-given-by-a-person-goes-to-the-lead",
        test_team_given_by_a_person_goes_to_the_lead);
    ADD("team-tickets-are-paged", test_team_tickets_are_paged);
    ADD("team-linked-tickets-are-left-out",
        test_team_linked_tickets_are_left_out);
    ADD("team-ticket-given-late-is-taken", test_team_ticket_given_late_is_taken);
    ADD("team-capped-does-not-hold-another",
        test_team_capped_does_not_hold_another);
    g_test_add_func("/venture-mirror/finds-pull-requests",
                    test_finds_pull_requests);

    return g_test_run();
}
