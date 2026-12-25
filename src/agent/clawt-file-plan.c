/*
 * clawt-file-plan.c - The writes to an agent's rendered files, as data
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-file-plan.h.  Everything here below "Applying" runs on the
 * render worker (src/core/daemon-render.c), so it reads nothing but the
 * plan and the files the plan names: no ClawtConfig, no agent object, no
 * daemon.  Everything above it runs where the plan is built.
 */

#include "clawtilla.h"
#include "agent/clawt-file-plan.h"

#include <glib/gstdio.h>
#include <string.h>

typedef enum {
    OP_ENSURE_DIR,
    OP_SCAFFOLD,
    OP_REGION,
    OP_WRITE,
    OP_REMOVE,
    OP_TOKEN,
    OP_SECRET,
    OP_MCP,
    OP_MEASURE,
    OP_PROBE,
    OP_LOGIN,
    OP_PRUNE
} OpKind;

/* One integration's `env`, resolved by the worker. */
typedef struct {
    gchar      *server;
    GHashTable *literals;   /* gchar* -> gchar*, owned */
    GHashTable *refs;       /* gchar* -> ClawtSecretRef*, owned */
    gchar      *base_dir;
    guint       timeout;
    gchar      *what;
} McpEnv;

typedef struct {
    OpKind               kind;
    gchar               *key;       /* what absorb() matches on */
    gchar               *path;
    gchar               *content;   /* scaffold/write: contents; region: section */
    gint                 mode;
    gint                 parent_mode;
    gboolean             only_if_changed;
    gboolean             mission;
    gboolean           (*rewrite_if)(const gchar *existing);
    gchar               *note;
    /* region */
    gchar               *begin;
    gchar               *end;
    ClawtFilePlanRegion  flavour;
    gchar               *slot_token;
    gchar               *slot_source;
    gchar               *slot_before;
    gchar               *slot_after;
    ClawtFilePlanSectionFunc section_func;   /* deferred region */
    gpointer             section_data;
    GDestroyNotify       section_destroy;
    /* secret */
    ClawtSecretRef      *ref;
    gchar               *base_dir;
    guint                timeout;
    gchar               *what;
    gchar               *json_member;
    gchar               *username;
    /* mcp */
    JsonObject          *clawtilla;
    JsonObject          *desktop;
    GHashTable          *wanted;    /* gchar* -> JsonObject*, owned */
    GPtrArray           *envs;      /* McpEnv*, owned */
    gchar               *own_path;  /* clawtilla's servers alone, or NULL */
    /* measure */
    GStrv                names;
    /* login */
    ClawtLoginPlan      *login;
} Op;

typedef struct {
    ClawtFilePlanReport  report;
    gchar               *prefix;
    GPtrArray           *ops;       /* Op*, owned */
} Group;

/* A directory the agent can write, and whether its links are followed. */
typedef struct {
    gchar    *path;
    gboolean  follow;
} Root;

struct _ClawtFilePlan {
    gchar     *agent_id;
    GPtrArray *groups;              /* Group*, owned */
    GPtrArray *roots;               /* Root*, owned */
};

/*
 * Where one op's path is judged from: the longest of the plan's roots it
 * is under.  A path under none is judged from its own directory, and
 * strictly: nobody said that its links may be followed.
 */
typedef struct {
    const gchar *root;
    gboolean     follow;
    gchar       *parent;            /* owned; what @root is when none is */
} Place;

static void
place_find(Place *place, ClawtFilePlan *self, const gchar *path)
{
    gsize best = 0;
    guint i;

    place->root = NULL;
    place->follow = FALSE;
    place->parent = NULL;

    for (i = 0; path != NULL && i < self->roots->len; i++) {
        Root *root = g_ptr_array_index(self->roots, i);
        gsize length = strlen(root->path);

        /* `workspace: /srv/kudu/` is the directory without the slash. */
        while (length > 1 && root->path[length - 1] == '/')
            length--;

        if (length < best || strncmp(path, root->path, length) != 0 ||
            (length > 1 && path[length] != '/' && path[length] != '\0'))
            continue;

        best = length;
        place->root = root->path;
        place->follow = root->follow;
    }

    if (place->root == NULL && path != NULL) {
        place->parent = g_path_get_dirname(path);
        place->root = place->parent;
    }
}

/* Reads a file of the plan's; FALSE and @error unset when it is missing. */
static gboolean
plan_read(Place *place, const gchar *path, gchar **contents, GError **error)
{
    g_autoptr(GError) local = NULL;

    if (clawt_beneath_read(place->root, path, place->follow,
                           CLAWT_BENEATH_TEXT_MAX, contents, NULL, &local))
        return TRUE;

    if (!g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        g_propagate_error(error, g_steal_pointer(&local));

    return FALSE;
}

/* Every write and removal goes through here, so the outcome counts it. */
static void
note_write(ClawtFilePlanOutcome *outcome, const gchar *path)
{
    (void)path;

    outcome->writes++;
}

static gboolean
plan_write_file(ClawtFilePlanOutcome *outcome, Place *place,
                const gchar *path, const gchar *content, gint mode,
                GError **error)
{
    note_write(outcome, path);

    return clawt_beneath_write(place->root, path, place->follow, content, -1,
                               mode, error);
}

/*
 * Whether @error says the file was not ours to write after all: it
 * appeared, or changed, between the plan being made (or the file being
 * read) and the write.  Not a failure -- the other writer wins.
 */
static gboolean
lost_to_another_writer(const GError *error)
{
    return g_error_matches(error, G_IO_ERROR, G_IO_ERROR_EXISTS) ||
           g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
}

/*
 * Writes @content only where @expected still is: created if @expected is
 * NULL and nothing is there, replaced if the file still holds @expected.
 * Sets *@lost (and returns TRUE) when somebody else got there first.
 */
static gboolean
plan_write_guarded(ClawtFilePlanOutcome *outcome, Place *place,
                   const gchar *path, const gchar *expected,
                   const gchar *content, gint mode, gboolean *lost,
                   GError **error)
{
    g_autoptr(GError) local = NULL;

    *lost = FALSE;

    if (clawt_beneath_write_if_unchanged(place->root, path, place->follow,
                                         expected, content, mode, &local)) {
        note_write(outcome, path);
        return TRUE;
    }

    if (lost_to_another_writer(local)) {
        *lost = TRUE;
        return TRUE;
    }

    g_propagate_error(error, g_steal_pointer(&local));
    return FALSE;
}

/* ── Building ─────────────────────────────────────────────────────── */

static void
mcp_env_free(gpointer data)
{
    McpEnv *env = data;

    g_free(env->server);
    g_clear_pointer(&env->literals, g_hash_table_unref);
    g_clear_pointer(&env->refs, g_hash_table_unref);
    g_free(env->base_dir);
    g_free(env->what);
    g_free(env);
}

static void
op_free(gpointer data)
{
    Op *op = data;

    g_free(op->key);
    g_free(op->path);
    g_free(op->content);
    g_free(op->note);
    g_free(op->begin);
    g_free(op->end);
    g_free(op->slot_token);
    g_free(op->slot_source);
    g_free(op->slot_before);
    g_free(op->slot_after);
    if (op->section_destroy != NULL && op->section_data != NULL)
        op->section_destroy(op->section_data);
    g_clear_pointer(&op->ref, clawt_secret_ref_free);
    g_free(op->base_dir);
    g_free(op->what);
    g_free(op->json_member);
    g_free(op->username);
    g_clear_pointer(&op->clawtilla, json_object_unref);
    g_clear_pointer(&op->desktop, json_object_unref);
    g_clear_pointer(&op->wanted, g_hash_table_unref);
    g_clear_pointer(&op->envs, g_ptr_array_unref);
    g_strfreev(op->names);
    g_clear_pointer(&op->login, clawt_login_plan_unref);
    g_free(op->own_path);
    g_free(op);
}

static void
group_free(gpointer data)
{
    Group *group = data;

    g_free(group->prefix);
    g_ptr_array_unref(group->ops);
    g_free(group);
}

static void
root_free(gpointer data)
{
    Root *root = data;

    g_free(root->path);
    g_free(root);
}

ClawtFilePlan *
clawt_file_plan_new(const gchar *agent_id)
{
    ClawtFilePlan *self = g_new0(ClawtFilePlan, 1);

    self->agent_id = g_strdup(agent_id);
    self->groups = g_ptr_array_new_with_free_func(group_free);
    self->roots = g_ptr_array_new_with_free_func(root_free);

    return self;
}

void
clawt_file_plan_add_root(ClawtFilePlan *self, const gchar *path,
                         gboolean follow)
{
    Root *root;
    guint i;

    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL);

    /* Said again is the newer answer. */
    for (i = 0; i < self->roots->len; i++) {
        root = g_ptr_array_index(self->roots, i);

        if (strcmp(root->path, path) == 0) {
            root->follow = follow;
            return;
        }
    }

    root = g_new0(Root, 1);
    root->path = g_strdup(path);
    root->follow = follow;
    g_ptr_array_add(self->roots, root);
}

gboolean
clawt_file_plan_has_root(ClawtFilePlan *self, const gchar *path)
{
    guint i;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    for (i = 0; i < self->roots->len; i++)
        if (strcmp(((Root *)g_ptr_array_index(self->roots, i))->path,
                   path) == 0)
            return TRUE;

    return FALSE;
}

void
clawt_file_plan_free(ClawtFilePlan *self)
{
    if (self == NULL)
        return;

    g_free(self->agent_id);
    g_ptr_array_unref(self->groups);
    g_ptr_array_unref(self->roots);
    g_free(self);
}

const gchar *
clawt_file_plan_get_agent_id(ClawtFilePlan *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->agent_id;
}

gboolean
clawt_file_plan_is_empty(ClawtFilePlan *self)
{
    guint i;

    g_return_val_if_fail(self != NULL, TRUE);

    for (i = 0; i < self->groups->len; i++) {
        Group *group = g_ptr_array_index(self->groups, i);

        if (group->ops->len > 0)
            return FALSE;
    }

    return TRUE;
}

void
clawt_file_plan_begin_group(ClawtFilePlan       *self,
                            ClawtFilePlanReport  report,
                            const gchar         *prefix)
{
    Group *group;

    g_return_if_fail(self != NULL);

    group = g_new0(Group, 1);
    group->report = report;
    group->prefix = g_strdup(prefix);
    group->ops = g_ptr_array_new_with_free_func(op_free);
    g_ptr_array_add(self->groups, group);
}

void
clawt_file_plan_retarget(ClawtFilePlan       *self,
                         ClawtFilePlanReport  from,
                         ClawtFilePlanReport  to)
{
    guint g;

    g_return_if_fail(self != NULL);

    for (g = 0; g < self->groups->len; g++) {
        Group *group = g_ptr_array_index(self->groups, g);

        if (group->report == from)
            group->report = to;
    }
}

/* The op is added to the group begun last, or to a fresh WARN group. */
static Op *
add_op(ClawtFilePlan *self, OpKind kind, const gchar *key_kind,
       const gchar *path)
{
    Group *group;
    Op *op;

    if (self->groups->len == 0)
        clawt_file_plan_begin_group(self, CLAWT_FILE_PLAN_REPORT_WARN, NULL);

    group = g_ptr_array_index(self->groups, self->groups->len - 1);

    op = g_new0(Op, 1);
    op->kind = kind;
    op->path = g_strdup(path);
    op->key = g_strconcat(key_kind, ":", path != NULL ? path : "", NULL);
    g_ptr_array_add(group->ops, op);

    return op;
}

/* The op added last, of @kind, or NULL. */
static Op *
last_op(ClawtFilePlan *self, OpKind kind)
{
    gint g;

    for (g = (gint)self->groups->len - 1; g >= 0; g--) {
        Group *group = g_ptr_array_index(self->groups, g);

        if (group->ops->len > 0) {
            Op *op = g_ptr_array_index(group->ops, group->ops->len - 1);

            return (op->kind == kind) ? op : NULL;
        }
    }

    return NULL;
}

void
clawt_file_plan_ensure_dir(ClawtFilePlan *self, const gchar *path, gint mode)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL);

    op = add_op(self, OP_ENSURE_DIR, "dir", path);
    op->mode = mode;
}

void
clawt_file_plan_scaffold(ClawtFilePlan *self,
                         const gchar   *path,
                         const gchar   *content,
                         gboolean     (*rewrite_if)(const gchar *existing),
                         const gchar   *rewrite_note,
                         gboolean       mission)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL && content != NULL);

    op = add_op(self, OP_SCAFFOLD, "scaffold", path);
    op->content = g_strdup(content);
    op->rewrite_if = rewrite_if;
    op->note = g_strdup(rewrite_note);
    op->mission = mission;
}

void
clawt_file_plan_region(ClawtFilePlan       *self,
                       const gchar         *path,
                       const gchar         *begin_marker,
                       const gchar         *end_marker,
                       const gchar         *section,
                       ClawtFilePlanRegion  flavour)
{
    Op *op;
    g_autofree gchar *key = NULL;

    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL && begin_marker != NULL &&
                     end_marker != NULL && section != NULL);

    key = g_strconcat("region:", begin_marker, NULL);
    op = add_op(self, OP_REGION, key, path);
    op->begin = g_strdup(begin_marker);
    op->end = g_strdup(end_marker);
    op->content = g_strdup(section);
    op->flavour = flavour;
}

void
clawt_file_plan_region_deferred(ClawtFilePlan            *self,
                                const gchar              *path,
                                const gchar              *begin_marker,
                                const gchar              *end_marker,
                                ClawtFilePlanSectionFunc  func,
                                gpointer                  data,
                                GDestroyNotify            destroy,
                                ClawtFilePlanRegion       flavour)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(func != NULL);
    g_return_if_fail(path != NULL && begin_marker != NULL &&
                     end_marker != NULL);

    /*
     * Made as an ordinary region with an empty section, so the key, the
     * absorb rule and the splice are the same op's: a newer plan's
     * deferred region replaces an older literal one and the other way
     * round.
     */
    clawt_file_plan_region(self, path, begin_marker, end_marker, "",
                           flavour);
    op = last_op(self, OP_REGION);
    g_return_if_fail(op != NULL);

    op->section_func = func;
    op->section_data = data;
    op->section_destroy = destroy;
}

void
clawt_file_plan_region_slot(ClawtFilePlan *self,
                            const gchar   *token,
                            const gchar   *source,
                            const gchar   *before,
                            const gchar   *after)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(token != NULL && before != NULL && after != NULL);

    op = last_op(self, OP_REGION);
    g_return_if_fail(op != NULL);

    g_free(op->slot_token);
    g_free(op->slot_source);
    g_free(op->slot_before);
    g_free(op->slot_after);
    op->slot_token = g_strdup(token);
    op->slot_source = g_strdup(source);
    op->slot_before = g_strdup(before);
    op->slot_after = g_strdup(after);
}

void
clawt_file_plan_write(ClawtFilePlan *self,
                      const gchar   *path,
                      const gchar   *content,
                      gint           mode,
                      gboolean       only_if_changed,
                      gint           parent_mode)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL && content != NULL);

    op = add_op(self, OP_WRITE, "file", path);
    op->content = g_strdup(content);
    op->mode = mode;
    op->only_if_changed = only_if_changed;
    op->parent_mode = parent_mode;
}

void
clawt_file_plan_remove(ClawtFilePlan *self, const gchar *path)
{
    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL);

    add_op(self, OP_REMOVE, "file", path);
}

void
clawt_file_plan_token(ClawtFilePlan *self, const gchar *path)
{
    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL);

    add_op(self, OP_TOKEN, "token", path);
}

void
clawt_file_plan_secret(ClawtFilePlan  *self,
                       const gchar    *path,
                       ClawtSecretRef *ref,
                       const gchar    *base_dir,
                       guint           timeout_seconds,
                       const gchar    *what,
                       const gchar    *json_member,
                       const gchar    *username)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL && ref != NULL && what != NULL);

    op = add_op(self, OP_SECRET, "file", path);
    op->ref = clawt_secret_ref_copy(ref);
    op->base_dir = g_strdup(base_dir);
    op->timeout = timeout_seconds;
    op->what = g_strdup(what);
    op->json_member = g_strdup(json_member);
    op->username = g_strdup(username);
}

void
clawt_file_plan_mcp(ClawtFilePlan *self,
                    const gchar   *path,
                    JsonObject    *clawtilla,
                    JsonObject    *desktop,
                    GHashTable    *wanted)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL && clawtilla != NULL && wanted != NULL);

    op = add_op(self, OP_MCP, "file", path);
    op->clawtilla = clawtilla;
    op->desktop = desktop;
    op->wanted = wanted;
    op->envs = g_ptr_array_new_with_free_func(mcp_env_free);
}

void
clawt_file_plan_mcp_own(ClawtFilePlan *self, const gchar *path)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL);

    op = last_op(self, OP_MCP);
    g_return_if_fail(op != NULL);

    g_free(op->own_path);
    op->own_path = g_strdup(path);
}

void
clawt_file_plan_prune(ClawtFilePlan *self, const gchar *dir,
                      const gchar * const *keep)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(dir != NULL && keep != NULL);

    op = add_op(self, OP_PRUNE, "prune", dir);
    op->names = g_strdupv((gchar **)keep);
}

void
clawt_file_plan_mcp_env(ClawtFilePlan *self,
                        const gchar   *server,
                        GHashTable    *literals,
                        GHashTable    *refs,
                        const gchar   *base_dir,
                        guint          timeout_seconds,
                        const gchar   *what)
{
    Op *op;
    McpEnv *env;

    g_return_if_fail(self != NULL);
    g_return_if_fail(server != NULL && literals != NULL && refs != NULL);

    op = last_op(self, OP_MCP);
    g_return_if_fail(op != NULL);

    env = g_new0(McpEnv, 1);
    env->server = g_strdup(server);
    env->literals = literals;
    env->refs = refs;
    env->base_dir = g_strdup(base_dir);
    env->timeout = timeout_seconds;
    env->what = g_strdup(what);
    g_ptr_array_add(op->envs, env);
}

void
clawt_file_plan_measure(ClawtFilePlan       *self,
                        const gchar         *workspace,
                        const gchar * const *names)
{
    Op *op;

    g_return_if_fail(self != NULL);

    op = add_op(self, OP_MEASURE, "measure", workspace);
    op->names = g_strdupv((gchar **)names);
}

void
clawt_file_plan_probe(ClawtFilePlan *self, const gchar *path)
{
    g_return_if_fail(self != NULL);
    g_return_if_fail(path != NULL);

    add_op(self, OP_PROBE, "probe", path);
}

void
clawt_file_plan_login(ClawtFilePlan *self, ClawtLoginPlan *login)
{
    Op *op;

    g_return_if_fail(self != NULL);
    g_return_if_fail(login != NULL);

    op = add_op(self, OP_LOGIN, "login", self->agent_id);
    g_clear_pointer(&op->login, clawt_login_plan_unref);
    op->login = clawt_login_plan_ref(login);
}

/* The servers of a .mcp.json op that are clawtilla's own. */
static JsonObject *
own_servers(Op *op)
{
    JsonObject *out = json_object_new();
    g_autoptr(GList) names = NULL;
    GList *l;

    if (op->clawtilla != NULL)
        json_object_set_object_member(out, "clawtilla",
                                      json_object_ref(op->clawtilla));
    if (op->desktop != NULL)
        json_object_set_object_member(out, "clawtilla-desktop",
                                      json_object_ref(op->desktop));
    if (op->wanted == NULL)
        return out;

    /* In a stable order, so the file is the same from render to render. */
    names = g_list_sort(g_hash_table_get_keys(op->wanted),
                        (GCompareFunc)g_strcmp0);
    for (l = names; l != NULL; l = l->next)
        json_object_set_object_member(
            out, l->data,
            json_object_ref(g_hash_table_lookup(op->wanted, l->data)));

    return out;
}

JsonObject *
clawt_file_plan_dup_mcp_servers(ClawtFilePlan *self)
{
    JsonObject *out = NULL;
    guint g;
    guint o;

    g_return_val_if_fail(self != NULL, NULL);

    for (g = 0; g < self->groups->len; g++) {
        Group *group = g_ptr_array_index(self->groups, g);

        for (o = 0; o < group->ops->len; o++) {
            Op *op = g_ptr_array_index(group->ops, o);

            if (op->kind != OP_MCP)
                continue;

            g_clear_pointer(&out, json_object_unref);
            out = own_servers(op);
        }
    }

    return out;
}

/* ── Coalescing ──────────────────────────────────────────────────── */

/* Ops that only create what is missing: the first of two is kept. */
static gboolean
op_keeps_first(Op *op)
{
    return op->kind == OP_ENSURE_DIR || op->kind == OP_SCAFFOLD ||
           op->kind == OP_TOKEN;
}

static Op *
find_op(ClawtFilePlan *self, const gchar *key)
{
    guint g;
    guint o;

    for (g = 0; g < self->groups->len; g++) {
        Group *group = g_ptr_array_index(self->groups, g);

        for (o = 0; o < group->ops->len; o++) {
            Op *op = g_ptr_array_index(group->ops, o);

            if (g_strcmp0(op->key, key) == 0)
                return op;
        }
    }

    return NULL;
}

static void
drop_op(ClawtFilePlan *self, Op *target)
{
    guint g;

    for (g = 0; g < self->groups->len; g++) {
        Group *group = g_ptr_array_index(self->groups, g);

        if (g_ptr_array_remove(group->ops, target))
            return;
    }
}

void
clawt_file_plan_absorb(ClawtFilePlan *self, ClawtFilePlan *newer)
{
    guint g;

    g_return_if_fail(self != NULL);

    if (newer == NULL)
        return;

    for (g = 0; g < newer->roots->len; g++) {
        Root *root = g_ptr_array_index(newer->roots, g);

        clawt_file_plan_add_root(self, root->path, root->follow);
    }

    /*
     * Each of the newer plan's ops against the older plan: a write
     * replaces the older write of the same thing, a create-if-missing is
     * dropped in favour of the older one.
     */
    for (g = 0; g < newer->groups->len; g++) {
        Group *group = g_ptr_array_index(newer->groups, g);
        guint o = 0;

        while (o < group->ops->len) {
            Op *op = g_ptr_array_index(group->ops, o);
            Op *older = find_op(self, op->key);

            if (older == NULL) {
                o++;
                continue;
            }

            /*
             * Two scaffolds of one file where only the newer carries the
             * mission (a rare race of create and a render): the mission
             * is the one to keep, as it would have been had it run first.
             */
            if (op_keeps_first(op) &&
                !(op->kind == OP_SCAFFOLD && op->mission && !older->mission)) {
                g_ptr_array_remove_index(group->ops, o);
                continue;
            }

            drop_op(self, older);
            o++;
        }
    }

    /* The older plan's groups first, then the newer's, emptied ones gone. */
    while (newer->groups->len > 0) {
        Group *group = g_ptr_array_steal_index(newer->groups, 0);

        if (group->ops->len == 0)
            group_free(group);
        else
            g_ptr_array_add(self->groups, group);
    }

    for (g = 0; g < self->groups->len;) {
        Group *group = g_ptr_array_index(self->groups, g);

        if (group->ops->len == 0)
            g_ptr_array_remove_index(self->groups, g);
        else
            g++;
    }

    clawt_file_plan_free(newer);
}

/* ── Applying ────────────────────────────────────────────────────── */

/* The region splice replace_region() did, on text already read. */
static gchar *
splice_append(const gchar *existing, const gchar *begin_marker,
              const gchar *end_marker, const gchar *section)
{
    const gchar *begin = strstr(existing, begin_marker);
    const gchar *end = (begin != NULL) ? strstr(begin, end_marker) : NULL;

    if (begin != NULL && end != NULL) {
        g_autofree gchar *head = g_strndup(existing, begin - existing);
        const gchar *tail = end + strlen(end_marker);

        /* The newline after the end marker belongs to the marker. */
        if (*tail == '\n')
            tail++;

        return g_strconcat(head, section, tail, NULL);
    }

    /*
     * Appended when the markers are not there -- a file scaffolded by an
     * older clawtilla, or one somebody edited them out of.  This file is
     * prose written by a person, and there is no position in it we could
     * claim to know is the right one.
     */
    {
        gboolean ends_blank = *existing == '\0' ||
                              g_str_has_suffix(existing, "\n\n");

        return g_strconcat(existing, ends_blank ? "" : "\n", section, NULL);
    }
}

/* The PROJECTS.org splice clawt_workspace_update_projects() did. */
static gchar *
splice_projects(const gchar *existing, const gchar *begin_marker,
                const gchar *end_marker, const gchar *section)
{
    const gchar *begin = strstr(existing, begin_marker);
    const gchar *end = (begin != NULL) ? strstr(begin, end_marker) : NULL;
    const gchar *at = existing;

    if (begin != NULL && end != NULL) {
        g_autofree gchar *head = g_strndup(existing, begin - existing);
        const gchar *tail = end + strlen(end_marker);

        if (*tail == '\n')
            tail++;
        /* An emptied region takes the blank line it was given with it. */
        if (*section == '\0' && *tail == '\n')
            tail++;

        return g_strconcat(head, section, tail, NULL);
    }

    if (*section == '\0')
        return g_strdup(existing);

    /* After the header lines: `#+title:` and its kind, if any. */
    while (g_str_has_prefix(at, "#+")) {
        const gchar *newline = strchr(at, '\n');

        if (newline == NULL) {
            at += strlen(at);
            break;
        }
        at = newline + 1;
    }

    {
        g_autofree gchar *head = g_strndup(existing, at - existing);
        gboolean needs_gap = (at != existing && *at != '\n');

        return g_strconcat(head, needs_gap ? "\n" : "", section, "\n", at,
                           NULL);
    }
}

/* The section with its slot filled from the slot's file, or emptied. */
static gchar *
fill_slot(Op *op, Place *source)
{
    g_autofree gchar *value = NULL;
    g_autofree gchar *filled = NULL;
    gchar **parts;
    gchar *section;

    if (op->slot_token == NULL)
        return g_strdup(op->content);

    if (op->slot_source != NULL &&
        plan_read(source, op->slot_source, &value, NULL)) {
        g_strstrip(value);
        if (*value != '\0')
            filled = g_strconcat(op->slot_before, value, op->slot_after,
                                 NULL);
    }

    parts = g_strsplit(op->content, op->slot_token, -1);
    section = g_strjoinv(filled != NULL ? filled : "", parts);
    g_strfreev(parts);

    return section;
}

/*
 * Every clawtilla region marker begins with one of these.  The body of a
 * region may hold text nobody vetted -- an operator-profile memory any
 * fleet-scope agent can add, a skill's description, a project brief --
 * and a line in it reading "# END clawtilla operator profile" ended the
 * region early: the next splice took everything up to that line as the
 * region and left the rest outside it, so the file grew on every start
 * and the injected text outlived the memory that wrote it (VENTURE #868).
 */
static const gchar *const MARKER_PREFIXES[] = {
    "# BEGIN clawtilla", "# END clawtilla", NULL
};

/*
 * @section with every marker between its own first and last line made
 * inert, so the only markers left are the two that frame it.  The text
 * stays readable; it simply no longer matches what the splice looks for.
 */
static gchar *
defang_markers(const gchar *section, const gchar *begin_marker,
               const gchar *end_marker)
{
    const gchar *body;
    const gchar *body_end;
    GString *out;
    gsize i;

    body = strstr(section, begin_marker);
    body = (body != NULL) ? body + strlen(begin_marker) : section;
    body_end = g_strrstr(body, end_marker);
    if (body_end == NULL)
        body_end = body + strlen(body);

    out = g_string_new_len(section, body - section);

    while (body < body_end) {
        const gchar *hit = NULL;
        gsize hit_len = 0;

        for (i = 0; MARKER_PREFIXES[i] != NULL; i++) {
            const gchar *at = g_strstr_len(body, body_end - body,
                                           MARKER_PREFIXES[i]);

            if (at != NULL && (hit == NULL || at < hit)) {
                hit = at;
                hit_len = strlen(MARKER_PREFIXES[i]);
            }
        }

        if (hit == NULL) {
            g_string_append_len(out, body, body_end - body);
            break;
        }

        /* "# END clawtilla" becomes "# (quoted) END clawtilla". */
        g_string_append_len(out, body, hit - body);
        g_string_append(out, "# (quoted) ");
        g_string_append_len(out, hit + 2, hit_len - 2);
        body = hit + hit_len;
    }

    g_string_append(out, body_end);

    return g_string_free(out, FALSE);
}

/* How often a region is spliced again into a file that kept changing. */
#define REGION_ATTEMPTS (3)

static gboolean
apply_region(Op *op, Place *place, Place *source,
             ClawtFilePlanOutcome *outcome, GError **error)
{
    g_autofree gchar *section = NULL;
    guint attempt;

    /* A deferred section is worked out here, on the worker. */
    if (op->section_func != NULL) {
        section = op->section_func(op->section_data);
        if (section == NULL)
            section = g_strdup("");
    } else {
        section = fill_slot(op, source);
    }

    if (*section != '\0') {
        gchar *defanged = defang_markers(section, op->begin, op->end);

        g_free(section);
        section = defanged;
    }

    /*
     * Everything outside the markers is the user's, so the splice is
     * made into the file as it is now and written only if it is still
     * that file at the rename (VENTURE #358 follow-up): an edit landing
     * in between is read back and spliced again, never overwritten.
     */
    for (attempt = 0; attempt < REGION_ATTEMPTS; attempt++) {
        g_autofree gchar *existing = NULL;
        g_autofree gchar *updated = NULL;
        g_autoptr(GError) refused = NULL;
        gboolean lost;

        /*
         * A workspace that has not been scaffolded yet is not an error:
         * the scaffolder runs first on every path that matters, and
         * refusing here would turn "this agent has no workspace" into
         * "this agent will not start".
         *
         * One that is there and is not to be read -- a link, a FIFO, a
         * file with no end -- is left as it is and said, and it is no
         * failure either: the group goes on to the files after it.
         * Reading it would have copied whatever it leads to into a file
         * the agent can read (VENTURE #1021).
         */
        if (!plan_read(place, op->path, &existing, &refused)) {
            if (refused != NULL)
                g_warning("%s; its %s region is not up to date",
                          refused->message, op->begin);
            return TRUE;
        }

        updated = (op->flavour == CLAWT_FILE_PLAN_REGION_PROJECTS)
            ? splice_projects(existing, op->begin, op->end, section)
            : splice_append(existing, op->begin, op->end, section);

        if (g_strcmp0(existing, updated) == 0)
            return TRUE;

        if (!plan_write_guarded(outcome, place, op->path, existing, updated, 0600,
                                &lost, error))
            return FALSE;
        if (!lost)
            return TRUE;
    }

    /* Still moving: left to its writer, and to the next render. */
    g_message("%s kept changing while its %s region was written; "
              "left as it is", op->path, op->begin);
    return TRUE;
}

static gboolean
apply_scaffold(Op *op, Place *place, ClawtFilePlanOutcome *outcome,
               GError **error)
{
    g_autofree gchar *existing = NULL;
    gboolean lost;

    /*
     * Never overwritten.  These are meant to be edited, and a start that
     * quietly restored the defaults would throw away the exact work this
     * exists to make possible -- except a file clawtilla itself wrote in
     * a shape it has since given up (see AGENTS_MD in clawt-workspace.c).
     */
    if (clawt_beneath_exists(place->root, op->path, place->follow)) {
        if (op->rewrite_if == NULL ||
            !plan_read(place, op->path, &existing, NULL) ||
            !op->rewrite_if(existing))
            return TRUE;
    }

    /*
     * Created only if it is still missing, and rewritten only if it still
     * holds the shape that was judged stale: the plan was made on the main
     * loop and runs here later, and a file written in between -- by the
     * user, an agent, a test -- is theirs (VENTURE #358 follow-up).  The
     * existence check above is only the cheap path; this is the one that
     * decides.
     */
    if (!plan_write_guarded(outcome, place, op->path, existing, op->content, 0600,
                            &lost, error))
        return FALSE;
    if (lost)
        return TRUE;

    if (existing != NULL && op->note != NULL)
        g_message("%s", op->note);

    if (op->mission)
        outcome->mission_written = TRUE;

    return TRUE;
}

/* Whether @path is the root, with or without a slash at the end. */
static gboolean
is_root_itself(Place *place, const gchar *path)
{
    gsize length = strlen(place->root);

    while (length > 1 && place->root[length - 1] == '/')
        length--;

    return strncmp(place->root, path, length) == 0 &&
           path[length + strspn(path + length, "/")] == '\0';
}

/*
 * @path made, with its mode.  A root itself was named by the
 * configuration, and is made the ordinary way; so is a directory outside
 * every root, which is no agent's to write.  Below a root it is made
 * from the root's own descriptor.
 */
static gboolean
plan_ensure_dir(Place *place, const gchar *path, gint mode, GError **error)
{
    if (place->parent != NULL || is_root_itself(place, path))
        return clawt_ensure_dir(path, mode, error);

    if (!g_file_test(place->root, G_FILE_TEST_IS_DIR) &&
        !clawt_ensure_dir(place->root, 0700, error))
        return FALSE;

    return clawt_beneath_mkdir(place->root, path, place->follow, mode, error);
}

static gboolean
apply_write(Op *op, Place *place, ClawtFilePlanOutcome *outcome,
            GError **error)
{
    if (op->only_if_changed) {
        g_autofree gchar *existing = NULL;

        if (plan_read(place, op->path, &existing, NULL) &&
            g_strcmp0(existing, op->content) == 0)
            return TRUE;
    }

    if (op->parent_mode != 0) {
        g_autofree gchar *parent = g_path_get_dirname(op->path);

        if (!plan_ensure_dir(place, parent, op->parent_mode, error))
            return FALSE;
    }

    return plan_write_file(outcome, place, op->path, op->content, op->mode, error);
}

/* Takes @token as the outcome's, wiping any earlier one. */
static void
set_token(ClawtFilePlanOutcome *outcome, gchar *token)
{
    if (outcome->token != NULL) {
        explicit_bzero(outcome->token, strlen(outcome->token));
        g_free(outcome->token);
    }
    outcome->token = token;
}

/* The token already at @path, into the outcome. */
static gboolean
read_token(ClawtFilePlanOutcome *outcome, Place *place, const gchar *path,
           GError **error)
{
    gchar *contents = NULL;

    if (!clawt_beneath_read(place->root, path, place->follow,
                            CLAWT_BENEATH_TEXT_MAX, &contents, NULL, error))
        return FALSE;

    g_strstrip(contents);

    /*
     * An empty file is no token: an agent cannot present one, and
     * nothing should match it.  Reported as a failure so the render's
     * log says why every link from this agent is refused.
     */
    if (*contents == '\0') {
        g_free(contents);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "the link token %s is empty; remove it and reload to "
                    "have a new one made", path);
        return FALSE;
    }

    set_token(outcome, contents);
    return TRUE;
}

static gboolean
apply_token(Op *op, Place *place, ClawtFilePlanOutcome *outcome,
            GError **error)
{
    g_autofree gchar *token = NULL;
    gboolean lost;

    /*
     * Created once and then left alone: regenerating it would lock out
     * an agent that is already connected -- it read the file at start
     * and has no reason to look again.
     *
     * Either way the token goes back in the outcome.  The daemon checks
     * every link handshake and every tool.rpc against it, and it reads
     * it from memory, not from this file (VENTURE #421): this worker is
     * the only place the file is read, so a token minted or replaced on
     * disk reaches the daemon with the render that found it.
     */
    if (clawt_beneath_exists(place->root, op->path, place->follow))
        return read_token(outcome, place, op->path, error);

    token = clawt_generate_token(error);
    if (token == NULL)
        return FALSE;

    /* Created only if still missing: one written meanwhile is in use. */
    if (!plan_write_guarded(outcome, place, op->path, NULL, token, 0600, &lost,
                            error))
        return FALSE;

    if (lost)
        return read_token(outcome, place, op->path, error);

    set_token(outcome, g_steal_pointer(&token));
    return TRUE;
}

static gchar *
json_text(JsonBuilder *builder)
{
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = json_builder_get_root(builder);

    json_generator_set_root(generator, root);

    return json_generator_to_data(generator, NULL);
}

static gboolean
apply_secret(Op *op, Place *place, ClawtFilePlanOutcome *outcome,
             GError **error)
{
    g_autoptr(GError) local = NULL;
    g_autofree gchar *value = NULL;
    g_autofree gchar *contents = NULL;

    value = clawt_secret_ref_resolve(op->ref, op->base_dir, op->timeout,
                                     &local);

    if (value == NULL) {
        g_autofree gchar *described = clawt_secret_ref_describe(op->ref);

        /* Named by reference, never by value. */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                    "%s: could not resolve %s: %s", op->what, described,
                    local != NULL ? local->message : "unknown reason");
        return FALSE;
    }

    if (op->username != NULL) {
        g_autoptr(JsonBuilder) builder = json_builder_new();

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "username");
        json_builder_add_string_value(builder, op->username);
        json_builder_set_member_name(builder, "password");
        json_builder_add_string_value(builder, value);
        json_builder_end_object(builder);
        contents = json_text(builder);
    } else if (op->json_member != NULL) {
        g_autoptr(JsonBuilder) builder = json_builder_new();

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, op->json_member);
        json_builder_add_string_value(builder, value);
        json_builder_end_object(builder);
        contents = json_text(builder);
    } else {
        contents = g_strdup(value);
    }

    /*
     * 0600 and no backup: a .bak of a credential file is a second copy of
     * the secret nobody asked for.
     */
    return plan_write_file(outcome, place, op->path, contents, 0600, error);
}

/*
 * One integration's `env`, resolved and set on its entry: literals and
 * secrets together, in name order, as clawt_integration_binding_resolve_env()
 * handed them to the old writer.
 */
static gboolean
resolve_mcp_env(McpEnv *env, JsonObject *entry, GError **error)
{
    g_autoptr(GHashTable) values = g_hash_table_new_full(g_str_hash,
                                                         g_str_equal,
                                                         NULL, g_free);
    g_autoptr(GList) names = NULL;
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    GList *l;

    g_hash_table_iter_init(&iter, env->literals);
    while (g_hash_table_iter_next(&iter, &key, &value))
        g_hash_table_insert(values, key, g_strdup(value));

    g_hash_table_iter_init(&iter, env->refs);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        g_autoptr(GError) local = NULL;
        gchar *resolved = clawt_secret_ref_resolve(value, env->base_dir,
                                                   env->timeout, &local);

        if (resolved == NULL) {
            g_autofree gchar *described = clawt_secret_ref_describe(value);

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                        "%s.%s: could not resolve %s: %s", env->what,
                        (const gchar *)key, described,
                        local != NULL ? local->message : "unknown reason");
            return FALSE;
        }

        g_hash_table_insert(values, key, resolved);
    }

    if (g_hash_table_size(values) == 0)
        return TRUE;

    {
        JsonObject *object = json_object_new();

        names = g_hash_table_get_keys(values);
        names = g_list_sort(g_steal_pointer(&names), (GCompareFunc)g_strcmp0);

        for (l = names; l != NULL; l = l->next)
            json_object_set_string_member(object, l->data,
                                          g_hash_table_lookup(values,
                                                              l->data));

        json_object_set_object_member(entry, "env", object);
    }

    return TRUE;
}

/*
 * clawtilla's servers and nothing else, for a CLI that must start no
 * others (computer.confine_tools).  Before the workspace's file is read,
 * and whatever is in it: that one is the agent's computer's to write.
 */
static gboolean
write_own_mcp(Op *op, Place *own, ClawtFilePlanOutcome *outcome,
              GError **error)
{
    g_autoptr(JsonObject) out = json_object_new();
    g_autoptr(JsonNode) root = json_node_new(JSON_NODE_OBJECT);
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autofree gchar *existing = NULL;
    g_autofree gchar *text = NULL;

    json_object_set_object_member(out, "mcpServers", own_servers(op));
    json_node_set_object(root, out);
    json_generator_set_root(generator, root);
    json_generator_set_pretty(generator, TRUE);
    text = json_generator_to_data(generator, NULL);

    if (plan_read(own, op->own_path, &existing, NULL) &&
        g_strcmp0(existing, text) == 0)
        return TRUE;

    return plan_write_file(outcome, own, op->own_path, text, 0600, error);
}

/* What a directory's files were made by: names, one to a line. */
#define PRUNE_LIST ".clawtilla"

/*
 * Removes from the directory what an earlier plan put there and this one
 * no longer does.  Only names on the list the last one left: a file
 * somebody else keeps there is not clawtilla's to delete.
 */
static gboolean
apply_prune(Op *op, Place *place, ClawtFilePlanOutcome *outcome,
            GError **error)
{
    g_autofree gchar *list = g_build_filename(op->path, PRUNE_LIST, NULL);
    g_autofree gchar *before = NULL;
    g_autofree gchar *joined = g_strjoinv("\n", op->names);
    g_autofree gchar *now = g_strconcat(joined, "\n", NULL);
    g_auto(GStrv) names = NULL;
    guint i;

    if (plan_read(place, list, &before, NULL) &&
        g_strcmp0(before, now) == 0)
        return TRUE;

    names = g_strsplit(before != NULL ? before : "", "\n", -1);
    for (i = 0; names[i] != NULL; i++) {
        g_autofree gchar *path = NULL;

        /* The list is where the agent can write: a name, never a path. */
        if (*names[i] == '\0' || strchr(names[i], '/') != NULL ||
            g_strcmp0(names[i], "..") == 0 || g_strcmp0(names[i], ".") == 0 ||
            g_strv_contains((const gchar * const *)op->names, names[i]))
            continue;

        path = g_build_filename(op->path, names[i], NULL);
        if (!clawt_beneath_exists(place->root, path, FALSE))
            continue;

        note_write(outcome, path);
        if (!clawt_beneath_remove(place->root, path, place->follow, error))
            return FALSE;
    }

    return plan_write_file(outcome, place, list, now, 0600, error);
}

static gboolean
apply_mcp(Op *op, Place *place, Place *own, ClawtFilePlanOutcome *outcome,
          GError **error)
{
    g_autoptr(GError) refused = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = NULL;
    g_autoptr(JsonObject) out = NULL;
    g_autofree gchar *existing_text = NULL;
    gboolean lost;
    g_autofree gchar *text = NULL;
    JsonObject *servers;
    JsonObject *previous = NULL;
    GList *members = NULL;
    GList *l;
    gboolean replaced = FALSE;
    gboolean replaced_desktop = FALSE;
    guint i;

    /*
     * The secrets first, so one that cannot be resolved fails the write
     * outright rather than leaving the agent a server entry whose
     * credentials are missing -- which starts, and then fails on the
     * first tool call, a long way from the cause.
     */
    for (i = 0; i < op->envs->len; i++) {
        McpEnv *env = g_ptr_array_index(op->envs, i);
        JsonObject *entry = g_hash_table_lookup(op->wanted, env->server);

        if (entry != NULL && !resolve_mcp_env(env, entry, error))
            return FALSE;
    }

    if (op->own_path != NULL && !write_own_mcp(op, own, outcome, error))
        return FALSE;

    /*
     * Everything else in the file is the user's, and is read back rather
     * than regenerated: only clawtilla's keys are managed.
     */
    if (plan_read(place, op->path, &existing_text, &refused) &&
        json_parser_load_from_data(parser, existing_text, -1, NULL)) {
        JsonNode *node = json_parser_get_root(parser);

        if (node != NULL && JSON_NODE_HOLDS_OBJECT(node)) {
            out = json_object_ref(json_node_get_object(node));

            if (json_object_has_member(out, "mcpServers") &&
                JSON_NODE_HOLDS_OBJECT(json_object_get_member(out,
                                                              "mcpServers")))
                previous = json_object_get_object_member(out, "mcpServers");
        }
    } else if (existing_text != NULL || refused != NULL) {
        /*
         * Unparseable, or not a file to read at all, and moved aside
         * rather than overwritten: it is something a person wrote, and a
         * stray comma is not a reason to delete their work without a copy
         * of it.
         */
        g_autofree gchar *aside = g_strconcat(op->path, ".bad", NULL);

        if (refused != NULL)
            g_warning("%s; keeping it as %s and writing a new one",
                      refused->message, aside);
        else
            g_warning("%s is not valid JSON; keeping it as %s", op->path,
                      aside);

        if (!clawt_beneath_rename(place->root, op->path, aside,
                                  place->follow, error))
            return FALSE;
        g_clear_pointer(&existing_text, g_free);
    }

    if (out == NULL)
        out = json_object_new();

    /*
     * Rebuilt in place rather than appended to, so clawtilla's entry
     * keeps whatever position it had: moving it would make the file differ
     * from itself on the next start and rewrite it under an open editor.
     */
    servers = json_object_new();

    if (previous != NULL)
        members = json_object_get_members(previous);

    for (l = members; l != NULL; l = l->next) {
        const gchar *name = l->data;

        if (g_strcmp0(name, "clawtilla") == 0) {
            json_object_set_object_member(servers, name,
                                          json_object_ref(op->clawtilla));
            replaced = TRUE;
            continue;
        }

        /*
         * The other keys clawtilla owns are prefixed, and one that should
         * no longer be there is dropped rather than carried: a stale
         * `clawtilla-desktop` starts an ssh to a VM that is not there.
         */
        if (g_strcmp0(name, "clawtilla-desktop") == 0) {
            if (op->desktop != NULL) {
                json_object_set_object_member(servers, name,
                                              json_object_ref(op->desktop));
                replaced_desktop = TRUE;
            }
            continue;
        }

        if (g_str_has_prefix(name, "clawtilla-")) {
            JsonObject *entry = g_hash_table_lookup(op->wanted, name);

            if (entry != NULL) {
                json_object_set_object_member(servers, name,
                                              json_object_ref(entry));
                g_hash_table_remove(op->wanted, name);
            }

            continue;
        }

        json_object_set_member(servers, name,
                               json_node_copy(json_object_get_member(previous,
                                                                     name)));
    }

    g_list_free(members);

    if (!replaced)
        json_object_set_object_member(servers, "clawtilla",
                                      json_object_ref(op->clawtilla));

    if (op->desktop != NULL && !replaced_desktop)
        json_object_set_object_member(servers, "clawtilla-desktop",
                                      json_object_ref(op->desktop));

    /* Whatever was not already in the file, in a stable order. */
    {
        g_autoptr(GList) fresh = g_hash_table_get_keys(op->wanted);
        GList *entry;

        fresh = g_list_sort(g_steal_pointer(&fresh), (GCompareFunc)g_strcmp0);

        for (entry = fresh; entry != NULL; entry = entry->next) {
            const gchar *key = entry->data;

            json_object_set_object_member(
                servers, key,
                json_object_ref(g_hash_table_lookup(op->wanted, key)));
        }
    }

    json_object_set_object_member(out, "mcpServers", servers);

    root = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(root, out);
    json_generator_set_root(generator, root);
    json_generator_set_pretty(generator, TRUE);
    text = json_generator_to_data(generator, NULL);

    /*
     * Not written when nothing changed.  An editor with the file open
     * reloads it on every daemon start otherwise.
     */
    if (g_strcmp0(existing_text, text) == 0)
        return TRUE;

    /*
     * Written only over the file that was merged: the servers that are
     * not clawtilla's are the user's, and an edit made since the read
     * above is theirs.  Not merged again -- op->wanted was consumed --
     * so it waits for the next render, which reads the new file.
     */
    if (!plan_write_guarded(outcome, place, op->path, existing_text, text, 0600,
                            &lost, error))
        return FALSE;
    if (lost)
        g_message("%s changed while it was being rewritten; left as it "
                  "is until the next render", op->path);

    return TRUE;
}

static void
apply_measure(Op *op, Place *place, ClawtFilePlanOutcome *outcome)
{
    g_clear_pointer(&outcome->identity, clawt_identity_size_free);
    outcome->identity = clawt_workspace_measure_identity_files(
        op->path != NULL && *op->path != '\0' ? op->path : NULL,
        place->follow,
        (const gchar * const *)op->names);
}

static gboolean
apply_op_at(Op *op, Place *place, Place *source,
            ClawtFilePlanOutcome *outcome, GError **error)
{
    switch (op->kind) {
    case OP_ENSURE_DIR:
        return plan_ensure_dir(place, op->path, op->mode, error);
    case OP_SCAFFOLD:
        return apply_scaffold(op, place, outcome, error);
    case OP_REGION:
        return apply_region(op, place, source, outcome, error);
    case OP_WRITE:
        return apply_write(op, place, outcome, error);
    case OP_REMOVE:
        /*
         * By its own name, so that a link which leads nowhere goes as well,
         * or through the operator's link to the directory it is in.
         */
        if (!clawt_beneath_exists(place->root, op->path, FALSE) &&
            !clawt_beneath_exists(place->root, op->path, place->follow))
            return TRUE;
        note_write(outcome, op->path);
        return clawt_beneath_remove(place->root, op->path, place->follow,
                                    error);
    case OP_TOKEN:
        return apply_token(op, place, outcome, error);
    case OP_SECRET:
        return apply_secret(op, place, outcome, error);
    case OP_MCP:
        return apply_mcp(op, place, source, outcome, error);
    case OP_PRUNE:
        return apply_prune(op, place, outcome, error);
    case OP_MEASURE:
        apply_measure(op, place, outcome);
        return TRUE;
    case OP_LOGIN:
        return clawt_login_plan_prepare(op->login, error);
    case OP_PROBE:
        if (clawt_beneath_exists(place->root, op->path, place->follow)) {
            if (outcome->present == NULL)
                outcome->present = g_hash_table_new_full(g_str_hash,
                                                         g_str_equal,
                                                         g_free, NULL);
            g_hash_table_add(outcome->present, g_strdup(op->path));
        }
        return TRUE;
    default:
        g_assert_not_reached();
    }

    return FALSE;
}

static gboolean
apply_op(ClawtFilePlan *self, Op *op, ClawtFilePlanOutcome *outcome,
         GError **error)
{
    Place place;
    Place source;
    gboolean ok;

    place_find(&place, self, op->path);
    /* The op's other file: a region's source, a .mcp.json's own copy. */
    place_find(&source, self, op->kind == OP_MCP ? op->own_path
                                                 : op->slot_source);
    ok = apply_op_at(op, &place, &source, outcome, error);
    g_free(place.parent);
    g_free(source.parent);

    return ok;
}

static void
failure_free(gpointer data)
{
    ClawtFilePlanFailure *failure = data;

    g_free(failure->prefix);
    g_clear_error(&failure->error);
    g_free(failure);
}

void
clawt_file_plan_apply(ClawtFilePlan *self, ClawtFilePlanOutcome *outcome)
{
    guint g;
    guint o;

    g_return_if_fail(self != NULL);
    g_return_if_fail(outcome != NULL);

    memset(outcome, 0, sizeof(*outcome));
    outcome->failures = g_ptr_array_new_with_free_func(failure_free);

    for (g = 0; g < self->groups->len; g++) {
        Group *group = g_ptr_array_index(self->groups, g);

        for (o = 0; o < group->ops->len; o++) {
            GError *error = NULL;

            if (apply_op(self, g_ptr_array_index(group->ops, o), outcome,
                         &error))
                continue;

            /* A group stops at its first failure; the next one carries on. */
            {
                ClawtFilePlanFailure *failure =
                    g_new0(ClawtFilePlanFailure, 1);

                failure->report = group->report;
                failure->prefix = g_strdup(group->prefix);
                failure->error = (error != NULL)
                    ? error
                    : g_error_new_literal(CLAWT_ERROR, CLAWT_ERROR_FAILED,
                                          "unknown failure");
                g_ptr_array_add(outcome->failures, failure);
            }
            break;
        }
    }
}

void
clawt_file_plan_outcome_clear(ClawtFilePlanOutcome *outcome)
{
    if (outcome == NULL)
        return;

    g_clear_pointer(&outcome->identity, clawt_identity_size_free);
    g_clear_pointer(&outcome->failures, g_ptr_array_unref);
    g_clear_pointer(&outcome->present, g_hash_table_unref);
    set_token(outcome, NULL);
}

gboolean
clawt_file_plan_run(ClawtFilePlan  *self,
                    gboolean       *mission_written,
                    GError        **error)
{
    ClawtFilePlanOutcome outcome;
    gboolean ok;

    g_return_val_if_fail(self != NULL, FALSE);

    clawt_file_plan_apply(self, &outcome);
    clawt_file_plan_free(self);

    if (mission_written != NULL)
        *mission_written = outcome.mission_written;

    ok = outcome.failures->len == 0;

    if (!ok) {
        ClawtFilePlanFailure *failure =
            g_ptr_array_index(outcome.failures, 0);

        g_propagate_error(error, g_steal_pointer(&failure->error));
    }

    clawt_file_plan_outcome_clear(&outcome);

    return ok;
}
