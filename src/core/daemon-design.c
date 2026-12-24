/*
 * daemon-design.c - The client surface: design.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/*
 * Keeps a reviewed draft, making room by dropping the *oldest*.
 *
 * Both tables evicted whichever entry a hash iteration reached first,
 * which is no order at all, while the comment above each promised the
 * oldest -- so a draft somebody was reading could be dropped in favour
 * of one abandoned an hour earlier (VENTURE #907).  Each draft carries
 * the sequence number it was kept at.
 */
void
clawt_daemon_keep_draft(GHashTable  *drafts,
                        const gchar *id,
                        GObject     *draft,
                        guint        max)
{
    static guint64 sequence;
    guint64 *stamp;

    g_return_if_fail(drafts != NULL && id != NULL && G_IS_OBJECT(draft));

    while (max > 0 && g_hash_table_size(drafts) >= max &&
           !g_hash_table_contains(drafts, id)) {
        GHashTableIter iter;
        gpointer key;
        gpointer value;
        gpointer oldest = NULL;
        guint64 oldest_stamp = G_MAXUINT64;

        g_hash_table_iter_init(&iter, drafts);

        while (g_hash_table_iter_next(&iter, &key, &value)) {
            guint64 *at = g_object_get_data(value, "clawt-draft-kept-at");
            guint64 when = (at != NULL) ? *at : 0;

            if (oldest == NULL || when < oldest_stamp) {
                oldest = key;
                oldest_stamp = when;
            }
        }

        if (oldest == NULL)
            break;

        g_hash_table_remove(drafts, oldest);
    }

    stamp = g_new(guint64, 1);
    *stamp = ++sequence;
    g_object_set_data_full(draft, "clawt-draft-kept-at", stamp, g_free);

    g_hash_table_insert(drafts, g_strdup(id), g_object_ref(draft));
}

/* Test only; see clawt_daemon_ai_test_set_provider(). */
static AiProvider *test_provider;

void
clawt_daemon_ai_test_set_provider(AiProvider *provider)
{
    g_clear_object(&test_provider);

    if (provider != NULL)
        test_provider = g_object_ref(provider);
}

AiProvider *
clawt_daemon_ai_test_get_provider(void)
{
    return test_provider;
}

typedef struct {
    ClawtDaemon        *daemon;     /* owned */
    ClawtAgentDesigner *designer;   /* owned */
    ClawtIpcPending    *pending;
} DesignJob;

static void
design_job_free(DesignJob *job)
{
    g_clear_object(&job->daemon);
    g_clear_object(&job->designer);
    g_free(job);
}

/*
 * The design conversation's answer, on the daemon's context, and the
 * reply design.agent deferred.
 */
static void
on_designed(GObject *source, GAsyncResult *result, gpointer user_data)
{
    DesignJob *job = user_data;
    ClawtAgentDesigner *designer = job->designer;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *preview = NULL;
    g_autofree gchar *draft_id = NULL;
    GHashTable *draft;

    draft = clawt_agent_designer_design_finish(
        CLAWT_AGENT_DESIGNER(source), result, &error);

    if (draft == NULL) {
        clawt_ipc_pending_respond(
            job->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(job->pending),
                                error->code, error->message));
        design_job_free(job);
        return;
    }

    preview = clawt_agent_designer_preview(designer);

    /*
     * Kept so design.commit creates exactly what was reviewed.
     * Bounded, because a client that designs and walks away should
     * not grow the daemon without limit.
     */
    draft_id = clawt_generate_token(NULL);

    if (draft_id == NULL)
        draft_id = g_strdup(g_hash_table_lookup(draft, "id"));

    clawt_daemon_keep_draft(job->daemon->drafts, draft_id,
                            G_OBJECT(designer), MAX_PENDING_DRAFTS);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "draft");
    json_builder_add_string_value(builder, draft_id);
    json_builder_set_member_name(builder, "yaml");
    json_builder_add_string_value(builder, preview);
    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder,
                                  g_hash_table_lookup(draft, "id"));

    /* The org files the model wrote, so a client can show them. */
    {
        GHashTable *files = clawt_agent_designer_get_files(designer);
        g_autoptr(GList) names = g_hash_table_get_keys(files);
        GList *f;

        names = g_list_sort(names, (GCompareFunc)g_strcmp0);

        json_builder_set_member_name(builder, "files");
        json_builder_begin_array(builder);

        for (f = names; f != NULL; f = f->next) {
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, f->data);
            json_builder_set_member_name(builder, "content");
            json_builder_add_string_value(
                builder, g_hash_table_lookup(files, f->data));
            json_builder_end_object(builder);
        }

        json_builder_end_array(builder);
    }

    json_builder_set_member_name(builder, "committed");
    json_builder_add_boolean_value(builder, FALSE);
    json_builder_set_member_name(builder, "notes");
    json_builder_add_string_value(
        builder, clawt_agent_designer_get_transcript(designer));
    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        job->pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(job->pending),
                               json_builder_get_root(builder)));
    design_job_free(job);
}

/* design.commit's answer, made once the agent exists. */
typedef struct {
    JsonNode *request;
    gchar    *draft_id;
    gchar    *agent_id;
    gboolean  start;
    JsonNode *reply;     /* made at once, outside a request */
} DesignCommit;

static void
design_commit_clear(gpointer data)
{
    DesignCommit *commit = data;

    json_node_unref(commit->request);
    g_free(commit->draft_id);
    g_free(commit->agent_id);
    g_clear_pointer(&commit->reply, json_node_unref);
}

static void
design_commit_release(gpointer data)
{
    g_rc_box_release_full(data, design_commit_clear);
}

/*
 * The save landed and the reload has run, or why not.  On an error the
 * answer held for the request is already the refusal, and the draft is
 * kept: the design was paid for, and committing it again is the retry.
 */
static void
on_design_committed(ClawtDaemon *self, const GError *error, gpointer data)
{
    DesignCommit *commit = data;
    g_autoptr(JsonBuilder) builder = NULL;
    JsonNode *reply;

    if (error != NULL) {
        if (self->settle_reply == NULL)
            commit->reply = clawt_ipc_error_new(commit->request, error->code,
                                                error->message);
        return;
    }

    g_hash_table_remove(self->drafts, commit->draft_id);
    clawt_agent_manager_load(self->agents, NULL);
    clawt_event_bus_emit(self->bus, "agent.created", commit->agent_id);

    builder = json_builder_new();
    json_builder_begin_object(builder);
    clawt_daemon_add_render_refusals(builder, NULL);
    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, commit->agent_id);
    json_builder_set_member_name(builder, "committed");
    json_builder_add_boolean_value(builder, TRUE);
    json_builder_end_object(builder);

    reply = clawt_ipc_response_new(commit->request,
                                   json_builder_get_root(builder));

    /*
     * The same start agent.create does, and for the same reason: an agent
     * designed and committed is an agent somebody wanted.  Without
     * holding the loop, the reply held until the start is over and its
     * outcome written in then (VENTURE #358).
     */
    if (commit->start)
        clawt_daemon_start_agent_into_reply(self, commit->agent_id, reply);

    if (!clawt_daemon_settle_reply(self, reply))
        commit->reply = reply;
}

JsonNode *
clawt_daemon_handle_design(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;

    builder = json_builder_new();
    *handled = TRUE;

    if (g_strcmp0(kind, "design.agent") == 0) {
        /*
         * The questionnaire.
         *
         * One free-text box asked the person to write a paragraph that
         * happened to contain everything the model needed, and a
         * paragraph that leaves out the boundaries produces an agent
         * with none.  Named questions ask for each thing once, and an
         * unanswered one is visibly unanswered rather than silently
         * absent.
         */
        static const struct {
            const gchar *field;
            const gchar *question;
        } questions[] = {
            { "purpose",     "What should this agent do?" },
            { "boundaries",  "What should it never do?" },
            { "needs",       "What does it need to work on: files, "
                             "commands, the network, nothing?" },
            { "personality", "How should it come across?" },
            { "projects",    "What is it working on, and where does that "
                             "live?" },
            { "notes",       "Anything else it should know?" },
            { NULL, NULL }
        };
        const gchar *description = clawt_ipc_payload_string(payload,
                                                            "description");
        g_autoptr(GString) brief = g_string_new(NULL);
        g_autoptr(ClawtAgentDesigner) designer = NULL;
        DesignJob *job;
        gboolean built;
        gsize i;

        for (i = 0; questions[i].field != NULL; i++) {
            const gchar *answer = clawt_ipc_payload_string(payload,
                                                            questions[i].field);

            if (answer == NULL || *answer == '\0')
                continue;

            g_string_append_printf(brief, "%s\n%s\n\n",
                                   questions[i].question, answer);
        }

        /*
         * The old single-field form still works.  The CLI takes a
         * sentence, and a client that has not been updated should keep
         * designing agents rather than start failing.
         */
        if (brief->len == 0 && description != NULL && *description != '\0')
            g_string_append(brief, description);

        if (brief->len == 0)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "answer at least one question, or "
                                       "send a description");

        designer = clawt_agent_designer_new(self->config);

        /*
         * An id or name the person typed is theirs.  Models rename
         * routinely -- to something they consider more descriptive --
         * and the agent then appears under a name nobody chose, with
         * any script that asked for the original looking at the wrong
         * agent.
         */
        clawt_agent_designer_pin_identity(
            designer, clawt_ipc_payload_string(payload, "id"),
            clawt_ipc_payload_string(payload, "name"));

        /*
         * And so is the computer, for a sharper reason than the name.
         * The designer cannot name a disk image, so a VM it chose by
         * itself never provisions -- it refuses naming computer.vm.image,
         * a setting nothing in the design ever set. The client collects
         * that above the Design button; this is where it arrives.
         */
        if (clawt_ipc_payload_string(payload, "computer") != NULL) {
            g_autoptr(GHashTable) settings =
                g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                      g_free);
            static const struct {
                const gchar *member;
                const gchar *key;
            } carried[] = {
                { "image",     "computer.container.image" },
                { "vm_image",  "computer.vm.image" },
                { "vm_cpus",   "computer.vm.cpus" },
                { "vm_memory", "computer.vm.memory_mb" },
                { "vm_disk",   "computer.vm.disk_gb" },
                /*
                 * The team is a choice made on the form, and the model
                 * has no way to know which teams exist -- so it is
                 * carried through rather than left for the designer to
                 * guess at, the same as the disk image.
                 */
                { "team",      "team" },
                { NULL, NULL }
            };
            gsize c;

            for (c = 0; carried[c].member != NULL; c++) {
                const gchar *value =
                    clawt_ipc_payload_string(payload, carried[c].member);

                if (value != NULL && *value != '\0')
                    g_hash_table_insert(settings, g_strdup(carried[c].key),
                                        g_strdup(value));
            }

            clawt_agent_designer_pin_computer(
                designer, clawt_ipc_payload_string(payload, "computer"),
                settings);
        }

        /*
         * The model that designs is chosen per request, falling back to
         * ai_assist.  The one that drafts an agent and the one that then
         * runs it have no reason to be the same: a person will often
         * want their best model for the first and a cheap one for the
         * second.
         */
        if (clawt_ipc_payload_string(payload, "provider") != NULL &&
            !clawt_config_get_boolean(self->config, "ai_assist.enabled"))
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_NOT_SUPPORTED,
                "AI-assisted agent creation is turned off; set "
                "ai_assist.enabled: true");

        /*
         * Built under the daemon's context: an API provider makes its
         * HTTP session when it is constructed, and the session answers
         * only on the context that was thread-default then -- the one
         * the conversation below runs on.
         */
        if (self->main_context != NULL)
            g_main_context_push_thread_default(self->main_context);

        if (test_provider != NULL) {
            clawt_agent_designer_set_provider(designer, test_provider);
            built = TRUE;
        } else if (clawt_ipc_payload_string(payload, "provider") != NULL)
            built = clawt_agent_designer_set_provider_by_name(
                designer, clawt_ipc_payload_string(payload, "provider"),
                clawt_ipc_payload_string(payload, "model"), &error);
        else
            built = clawt_agent_designer_use_configured_provider(designer,
                                                                 &error);

        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);

        if (!built)
            return clawt_ipc_error_new(request, error->code, error->message);

        job = g_new0(DesignJob, 1);
        job->daemon = g_object_ref(self);
        job->designer = g_object_ref(designer);
        job->pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (job->pending == NULL) {
            design_job_free(job);
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered "
                                       "later");
        }

        /*
         * Answered later, from on_designed().  This ran the whole model
         * conversation -- up to ai_assist.max_turns round trips --
         * inside the IPC handler, in a nested loop on the daemon's
         * context: every client waited, and every other source re-entered
         * underneath it, a config reload or a second design.agent among
         * them (VENTURE #872).  The run is asynchronous on the daemon's
         * context instead, pushed by name like the provider above.
         */
        if (self->main_context != NULL)
            g_main_context_push_thread_default(self->main_context);

        clawt_agent_designer_design_async(designer, brief->str, NULL,
                                          on_designed, job);

        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);

        return NULL;
    }

    if (g_strcmp0(kind, "design.commit") == 0) {
        const gchar *draft_id = clawt_ipc_payload_string(payload, "draft");
        ClawtAgentDesigner *designer = (draft_id != NULL)
            ? g_hash_table_lookup(self->drafts, draft_id) : NULL;
        ClawtAgentConfig *created;
        DesignCommit *commit;
        JsonNode *reply;

        /*
         * Creates the design that was reviewed, rather than asking the
         * model again.  A second run is a fresh conversation and would
         * produce something else -- which makes the preview a
         * demonstration rather than a decision.
         */
        if (designer == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such draft; design it again");

        {
            ClawtFilePlan *files = clawt_file_plan_new(NULL);

            /*
             * The drafted files and the scaffold, queued for the render
             * worker ahead of the render below rather than written here
             * on the loop (VENTURE #416).
             */
            /* a reload since the design made a new one (VENTURE #1001) */
            clawt_agent_designer_set_config(designer, self->config);
            created = clawt_agent_designer_commit_into(designer, files,
                                                       &error);

            if (created == NULL) {
                clawt_file_plan_free(files);
                g_hash_table_remove(self->drafts, draft_id);
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
            }

            clawt_daemon_render_enqueue(self, files, NULL, NULL, NULL);
        }

        commit = g_rc_box_new0(DesignCommit);
        commit->request = json_node_ref(request);
        commit->draft_id = g_strdup(draft_id);
        commit->agent_id = g_strdup(clawt_agent_config_get_id(created));
        commit->start = clawt_ipc_payload_boolean(payload, "start", TRUE);

        if (!clawt_config_save(self->config, &error)) {
            clawt_config_remove_agent(self->config, commit->agent_id);
            design_commit_release(commit);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        /*
         * As agent.create does it (VENTURE #251): the agent is made, and
         * the answer with it, once the save has landed.  A refused one
         * reloads the file as it stands, so the agent is not left in
         * memory for the next save to write after the person was told it
         * had failed (VENTURE #1002).
         */
        clawt_daemon_reload_after_save_full(self, on_design_committed,
                                            g_rc_box_acquire(commit),
                                            design_commit_release);
        reply = g_steal_pointer(&commit->reply);

        /* the request's answer is replaced as the save settles */
        if (reply == NULL) {
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "id");
            json_builder_add_string_value(builder, commit->agent_id);
            json_builder_end_object(builder);
            reply = clawt_ipc_response_new(request,
                                           json_builder_get_root(builder));
        }
        design_commit_release(commit);

        return reply;
    }

    if (g_strcmp0(kind, "design.discard") == 0) {
        const gchar *draft_id = clawt_ipc_payload_string(payload, "draft");

        if (draft_id != NULL)
            g_hash_table_remove(self->drafts, draft_id);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "discarded");
        json_builder_add_boolean_value(builder, TRUE);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    *handled = FALSE;
    return NULL;
}
