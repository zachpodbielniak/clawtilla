/*
 * daemon-media.c - Meshy and PixelLab for agents: keys, jobs and files
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent's `meshy` or `pixellab` integration names a key; the
 * clawtilla_meshy_* and clawtilla_pixellab_* tools reach the service
 * through the client built here, which the tools ask both whether to
 * offer themselves and what to call -- the daemon-search.c shape.
 *
 * - The key is resolved here and handed to ai-glib's client; it never
 *   reaches the agent, a log line or a reply.
 * - A job is remembered (`<state_dir>/media/jobs.json`) with the agent
 *   that started it, so one agent cannot read or cancel another's, and
 *   a restart does not lose the way to its results.  Meshy deletes them
 *   after about three days, which is why they are saved when first seen
 *   done rather than linked.
 * - Results are fetched with a cap enforced while they are read, https
 *   only and with no credential -- but for the one kind only the key
 *   opens, which carries it and refuses a redirect -- into the agent's
 *   exchange directory
 *   (`<agent>/media/<job>/`), else its workspace, beside a
 *   provenance.yaml.
 * - What each call cost goes into the agent's media-spend file, which
 *   the daily caps read (clawt-mailbox-router.c).
 * - Whether a generation may run at all is decided before this is
 *   reached: every generate tool asks unless a policy rule allows it.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "clawt-http.h"
#include "clawt-store-writer.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* set on a client whose key came from a `command:` reference */
#define KEY_FROM_COMMAND "clawt-key-from-command"

/* ── Which agents have which service ─────────────────────────────── */

/* The agent's binding of @service, or NULL.  one_per_agent: the first. */
static ClawtIntegrationBinding *
media_binding(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *service
){
	ClawtAgentConfig *agent = clawt_config_get_agent(self->config, agent_id);
	g_autoptr(GPtrArray) bindings = NULL;
	guint i;

	if (agent == NULL || clawt_agent_config_is_shadow(agent))
		return NULL;

	bindings = clawt_integration_resolve_for_agent(self->config, agent);
	for (i = 0; bindings != NULL && i < bindings->len; i++) {
		ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);

		if (g_strcmp0(clawt_integration_binding_get_info(binding)->id,
		              service) == 0)
			return clawt_integration_binding_ref(binding);
	}

	return NULL;
}

static gboolean
media_available(
	const gchar *agent_id,
	const gchar *service,
	gpointer     user_data
){
	ClawtIntegrationBinding *binding = media_binding(user_data, agent_id,
	                                                 service);

	if (binding == NULL)
		return FALSE;
	clawt_integration_binding_unref(binding);
	return TRUE;
}

/* Overwrites a key before freeing it, as ai-glib does with its own copy. */
static void
wipe_token(
	gchar *token
){
	if (token == NULL)
		return;
	memset(token, 0, strlen(token));
	g_free(token);
}

/*
 * The key @binding names, read from the daemon's secrets -- never from
 * anything an agent sent, and never waited for: whoever needs it asks for
 * it first (key_ref()).  The one spelling both the client and
 * the keyed fetch use (fetch_keyed()), so they cannot read two keys.
 */
static gchar *
binding_token(
	ClawtDaemon              *self,
	ClawtIntegrationBinding  *binding,
	const gchar              *service,
	GError                  **error
){
	g_autoptr(ClawtSecretRef) ref = clawt_integration_binding_get_secret(binding,
	                                                                     "token");
	g_autofree gchar *used_by = NULL;
	gchar *token;

	if (ref == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "the %s integration '%s' names no key (token)",
		            clawt_media_service_label(service),
		            clawt_integration_binding_get_name(binding));
		return NULL;
	}

	used_by = g_strdup_printf("integration '%s'",
	                          clawt_integration_binding_get_name(binding));
	token = clawt_daemon_secret_read(self, ref, used_by, error);
	if (token == NULL)
		g_prefix_error(error, "the %s key for integration '%s': ",
		               clawt_media_service_label(service),
		               clawt_integration_binding_get_name(binding));
	return token;
}

/* The key stored with `clawtilla office api-key`, or %NULL. */
static gchar *
office_stored_key(
	ClawtDaemon *self,
	const gchar *service
){
	g_autofree gchar *secrets_dir = clawt_config_get_path_value(self->config,
	                                                            "secrets.dir");
	g_autofree gchar *file = secrets_dir != NULL
		? g_strdup_printf("%s/office/%s.key", secrets_dir, service) : NULL;
	gchar *key = NULL;

	if (file == NULL || !g_file_get_contents(file, &key, NULL, NULL))
		return NULL;

	g_strstrip(key);
	if (*key != '\0')
		return key;
	wipe_token(key);
	return NULL;
}

/* The first agent with @service bound, whose key the office uses. */
static const gchar *
office_lender(
	ClawtDaemon *self,
	const gchar *service
){
	GPtrArray *agents = clawt_config_get_agents(self->config);
	guint i;

	for (i = 0; agents != NULL && i < agents->len; i++) {
		const gchar *id = clawt_agent_config_get_id(
			g_ptr_array_index(agents, i));

		if (media_available(id, service, self))
			return id;
	}
	return NULL;
}

/*
 * What @agent_id's key for @service (the office's, for %NULL) is read
 * from, to be asked for before it is read; %NULL when nothing has to be:
 * no such binding, or the office's own stored key.
 */
static ClawtSecretRef *
key_ref(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *service
){
	ClawtIntegrationBinding *binding;
	ClawtSecretRef *ref;

	if (agent_id == NULL) {
		gchar *stored = office_stored_key(self, service);

		if (stored != NULL) {
			wipe_token(stored);
			return NULL;
		}
		agent_id = office_lender(self, service);
		if (agent_id == NULL)
			return NULL;
	}

	binding = media_binding(self, agent_id, service);
	if (binding == NULL)
		return NULL;
	ref = clawt_integration_binding_get_secret(binding, "token");
	clawt_integration_binding_unref(binding);
	return ref;
}

/*
 * @agent_id's key for @service, read as its client is built; for the
 * office (@agent_id %NULL), as clawt_daemon_media_office_client() finds
 * one: the stored office key, else the first agent's binding.
 */
static gchar *
media_token(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	const gchar  *service,
	GError      **error
){
	ClawtIntegrationBinding *binding;
	gchar *token;

	if (agent_id == NULL) {
		const gchar *lender;

		token = office_stored_key(self, service);
		if (token != NULL)
			return token;

		lender = office_lender(self, service);
		if (lender != NULL)
			return media_token(self, lender, service, error);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "no %s key for the office", clawt_media_service_label(service));
		return NULL;
	}

	binding = media_binding(self, agent_id, service);
	if (binding == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "no %s integration is bound to %s",
		            clawt_media_service_label(service), agent_id);
		return NULL;
	}
	token = binding_token(self, binding, service, error);
	clawt_integration_binding_unref(binding);
	return token;
}

/* The name a client is kept under. */
static gchar *
client_key(
	const gchar    *agent_id,
	const gchar    *service,
	const gchar    *url,
	ClawtSecretRef *ref
){
	g_autofree gchar *described = ref != NULL
		? clawt_secret_ref_describe(ref) : NULL;

	return g_strdup_printf("%s\x1f%s\x1f%s\x1f%s", agent_id, service,
	                       url != NULL ? url : "",
	                       described != NULL ? described : "");
}

/* Whether media_client() has one already, and so reads no key. */
static gboolean
has_client(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *service
){
	ClawtIntegrationBinding *binding = media_binding(self, agent_id, service);
	g_autoptr(ClawtSecretRef) ref = NULL;
	g_autofree gchar *key = NULL;

	if (self->media_client_factory != NULL || binding == NULL) {
		g_clear_pointer(&binding, clawt_integration_binding_unref);
		return TRUE;
	}
	ref = clawt_integration_binding_get_secret(binding, "token");
	key = client_key(agent_id, service,
	                 clawt_integration_binding_get_string(binding, "url"), ref);
	clawt_integration_binding_unref(binding);
	return g_hash_table_contains(self->media_clients, key);
}

/*
 * The client for @agent_id's @service, cached per agent, server and key
 * locator so a changed key is a new client.  Built with the daemon's
 * context pushed: libsoup binds a session to the context that was
 * thread-default when it was made.
 */
static AiMediaGenerator *
media_client(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	const gchar  *service,
	GError      **error
){
	ClawtIntegrationBinding *binding;
	g_autoptr(ClawtSecretRef) ref = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *token = NULL;
	const gchar *url;
	AiMediaGenerator *client;

	binding = media_binding(self, agent_id, service);
	if (binding == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "no %s integration is bound to %s",
		            clawt_media_service_label(service), agent_id);
		return NULL;
	}

	/* The test seam: the binding is still required, the service is not. */
	if (self->media_client_factory != NULL) {
		clawt_integration_binding_unref(binding);
		return self->media_client_factory(self, service);
	}

	url = clawt_integration_binding_get_string(binding, "url");
	ref = clawt_integration_binding_get_secret(binding, "token");
	key = client_key(agent_id, service, url, ref);

	client = g_hash_table_lookup(self->media_clients, key);
	if (client != NULL) {
		clawt_integration_binding_unref(binding);
		return g_object_ref(client);
	}

	token = binding_token(self, binding, service, error);
	if (token == NULL) {
		clawt_integration_binding_unref(binding);
		return NULL;
	}

	g_main_context_push_thread_default(self->main_context);
	if (g_strcmp0(service, "meshy") == 0) {
		AiMeshyClient *meshy = ai_meshy_client_new_with_api_key(token);

		if (url != NULL && *url != '\0')
			ai_meshy_client_set_base_url(meshy, url);
		client = AI_MEDIA_GENERATOR(meshy);
	} else {
		AiPixellabClient *pixellab = ai_pixellab_client_new_with_api_key(token);

		if (url != NULL && *url != '\0')
			ai_pixellab_client_set_base_url(pixellab, url);
		client = AI_MEDIA_GENERATOR(pixellab);
	}
	g_main_context_pop_thread_default(self->main_context);
	wipe_token(g_steal_pointer(&token));

	if (clawt_secret_ref_get_backend(ref) == CLAWT_SECRET_BACKEND_COMMAND)
		g_object_set_data(G_OBJECT(client), KEY_FROM_COMMAND,
		                  GINT_TO_POINTER(1));
	/* one made with a key that cannot be read again is for this use only */
	if (clawt_daemon_secret_is_current(self, ref))
		g_hash_table_insert(self->media_clients, g_steal_pointer(&key),
		                    g_object_ref(client));
	clawt_integration_binding_unref(binding);

	return client;
}

/* ── The jobs we started ─────────────────────────────────────────── */

static gchar *
jobs_path(
	ClawtDaemon *self
){
	return g_build_filename(self->state_dir, "media", "jobs.json", NULL);
}

/* ── Writes on the store writer (VENTURE #416) ──────────────────── */

/*
 * A finished job used to write its provenance file, append its spend and
 * rewrite the job list on the daemon's context, from the poll that saw it
 * finish.  Each is a store job now: serialised here, written on the
 * writer, in the order they were pushed.
 */
typedef struct {
	gchar *root;      /* nullable: the agent-writable directory it is in */
	gboolean follow;
	gchar *path;
	gchar *text;
	gchar *what;      /* for the warning: "provenance", "the job list" */
	gchar *agent_id;  /* nullable */
} FileJob;

static void
file_job_free(
	gpointer data
){
	FileJob *job = data;

	g_free(job->root);
	g_free(job->path);
	g_free(job->text);
	g_free(job->what);
	g_free(job->agent_id);
	g_free(job);
}

static void
file_job_run(
	gpointer data
){
	FileJob *job = data;
	g_autofree gchar *dir = g_path_get_dirname(job->path);
	g_autoptr(GError) error = NULL;

	if (job->root != NULL) {
		if (!clawt_beneath_write(job->root, job->path, job->follow,
		                         job->text, -1, 0600, &error))
			g_warning("media: %s%s%s not written: %s",
			          job->agent_id != NULL ? job->agent_id : "",
			          job->agent_id != NULL ? ": " : "", job->what,
			          error->message);
		return;
	}

	if (g_mkdir_with_parents(dir, 0700) != 0) {
		g_warning("media: %s%s%s not written: cannot make %s: %s",
		          job->agent_id != NULL ? job->agent_id : "",
		          job->agent_id != NULL ? ": " : "", job->what, dir,
		          g_strerror(errno));
		return;
	}

	if (!clawt_write_file_atomic(job->path, job->text, -1, 0600, FALSE,
	                             &error))
		g_warning("media: %s%s%s not written: %s",
		          job->agent_id != NULL ? job->agent_id : "",
		          job->agent_id != NULL ? ": " : "", job->what,
		          error->message);
}

/*
 * Queues @text to replace @path, atomically, on the store writer.  With
 * @root the file is in a directory an agent can write, below @root.
 */
static void
write_file_queued(
	const gchar *root,
	gboolean     follow,
	const gchar *path,
	gchar       *text,
	const gchar *what,
	const gchar *agent_id
){
	FileJob *job = g_new0(FileJob, 1);

	job->root = g_strdup(root);
	job->follow = follow;
	job->path = g_strdup(path);
	job->text = text;
	job->what = g_strdup(what);
	job->agent_id = g_strdup(agent_id);

	clawt_store_writer_push(file_job_run, job, file_job_free);
}

typedef struct {
	GWeakRef      daemon;
	GMainContext *context;   /* owned: where the daily caps are told */
	gchar        *agent_id;
	gchar        *path;
	gchar        *service;
	gchar        *operation;
	gchar        *job_id;
	gint64        micro_usd;
	gint64        credits;
} SpendJob;

static void
spend_job_free(
	gpointer data
){
	SpendJob *job = data;

	g_weak_ref_clear(&job->daemon);
	g_clear_pointer(&job->context, g_main_context_unref);
	g_free(job->agent_id);
	g_free(job->path);
	g_free(job->service);
	g_free(job->operation);
	g_free(job->job_id);
	g_free(job);
}

/* Back on the daemon's context, once the line is on disk. */
static gboolean
spend_job_landed(
	gpointer data
){
	SpendJob *job = data;
	g_autoptr(ClawtDaemon) self = g_weak_ref_get(&job->daemon);

	/* the daily caps read it again (VENTURE #311), now that it is there */
	if (self != NULL && self->router != NULL)
		clawt_mailbox_router_note_spend(self->router, job->agent_id);

	return G_SOURCE_REMOVE;
}

static void
spend_job_run(
	gpointer data
){
	SpendJob *job = data;
	g_autoptr(GError) error = NULL;

	if (!clawt_media_spend_record(job->path, job->service, job->operation,
	                              job->job_id, job->micro_usd, job->credits,
	                              &error))
		g_warning("media: %s: spend not recorded: %s", job->agent_id,
		          error->message);

	clawt_store_writer_return(job->context, spend_job_landed, job,
	                          spend_job_free);
}

static void
jobs_save(
	ClawtDaemon *self
){
	g_autofree gchar *path = jobs_path(self);
	g_autofree gchar *text = NULL;

	if (self->media_jobs == NULL)
		return;

	/* serialised now, so a later change is a later write (VENTURE #416) */
	text = json_to_string(self->media_jobs, TRUE);
	write_file_queued(NULL, FALSE, path, g_steal_pointer(&text), "the job list", NULL);
}

static void
jobs_load(
	ClawtDaemon *self
){
	g_autofree gchar *path = jobs_path(self);
	g_autoptr(JsonParser) parser = json_parser_new();

	g_clear_pointer(&self->media_jobs, json_node_unref);

	if (g_file_test(path, G_FILE_TEST_EXISTS) &&
	    json_parser_load_from_file(parser, path, NULL) &&
	    JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
		self->media_jobs = json_node_copy(json_parser_get_root(parser));

	if (self->media_jobs == NULL) {
		/* take, not init: init refs the object, and a new one would leak */
		self->media_jobs = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(self->media_jobs, json_object_new());
	}
}

/* The record of @job_id, or NULL; keyed by service, since ids may collide. */
static JsonObject *
job_record(
	ClawtDaemon *self,
	const gchar *service,
	const gchar *job_id
){
	g_autofree gchar *key = g_strdup_printf("%s:%s", service, job_id);
	JsonObject *jobs = json_node_get_object(self->media_jobs);

	if (job_id == NULL || !json_object_has_member(jobs, key))
		return NULL;

	return json_object_get_object_member(jobs, key);
}

static void
job_remember(
	ClawtDaemon *self,
	const gchar *service,
	const gchar *job_id,
	const gchar *agent_id,
	const gchar *operation,
	const gchar *prompt
){
	JsonObject *record = json_object_new();

	json_object_set_string_member(record, "agent", agent_id);
	json_object_set_string_member(record, "operation",
	                              operation != NULL ? operation : "");
	if (prompt != NULL)
		json_object_set_string_member(record, "prompt", prompt);
	json_object_set_int_member(record, "created",
	                           g_get_real_time() / G_USEC_PER_SEC);
	{
		g_autofree gchar *key = g_strdup_printf("%s:%s", service, job_id);

		/* the name is copied; the record is taken */
		json_object_set_object_member(json_node_get_object(self->media_jobs),
		                              key, record);
	}
	jobs_save(self);
}

/* ── A call in flight ────────────────────────────────────────────── */

typedef struct {
	ClawtDaemon         *daemon;     /* owned ref */
	gchar               *agent_id;
	gchar               *service;
	gchar               *tool;
	gchar               *operation;
	gchar               *prompt;
	gchar               *job_id;     /* as the agent knows it */
	gchar               *poll_id;    /* as the service knows it now */
	AiMediaGenerator    *client;     /* owned */
	ClawtMcpMediaReply   reply;
	gpointer             reply_data;

	/* saving a finished job */
	AiMediaJob          *job;        /* owned */
	gchar               *root;       /* the agent-writable directory... */
	gchar               *dir;        /* ...and where in it they go */
	gboolean             follow;     /* clawt_agent_config_follows_links() */
	gchar              **names;      /* result names still to fetch */
	guint                at;
	GPtrArray           *files;      /* file names written */
	GBytes              *preview;    /* a small PNG to show, or NULL */
	gchar               *failures;   /* what could not be fetched */
	SoupMessage         *message;    /* the fetch in flight, for its status */
} MediaCall;

static void
media_call_free(
	MediaCall *call
){
	g_clear_object(&call->daemon);
	g_free(call->agent_id);
	g_free(call->service);
	g_free(call->tool);
	g_free(call->operation);
	g_free(call->prompt);
	g_free(call->job_id);
	g_free(call->poll_id);
	g_clear_object(&call->client);
	g_clear_object(&call->job);
	g_free(call->root);
	g_free(call->dir);
	g_strfreev(call->names);
	g_clear_pointer(&call->files, g_ptr_array_unref);
	g_clear_pointer(&call->preview, g_bytes_unref);
	g_free(call->failures);
	g_clear_object(&call->message);
	g_free(call);
}

/* Answers once and frees the call. */
static void
answer(
	MediaCall   *call,
	const gchar *text,
	gboolean     is_error
){
	call->reply(text, is_error ? NULL : call->preview, is_error,
	            call->reply_data);
	media_call_free(call);
}

/* ── Reading pictures the agent named ────────────────────────────── */

/*
 * @path made real and checked against the places the agent may read
 * from: its workspace and the exchange.  Canonicalised first, so `..`
 * and a symlink pointing outward fail the same test.  A relative path is
 * the workspace's.  @root is which of the two it is in, for the read to be
 * made below it: judging a name and opening it later are two questions of
 * a directory the agent can change in between (VENTURE #1021).
 */
static gchar *
readable_path(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	const gchar  *path,
	gchar       **root_out,
	GError      **error
){
	ClawtAgentConfig *agent = clawt_config_get_agent(self->config, agent_id);
	g_autofree gchar *workspace = agent != NULL
		? clawt_agent_config_get_workspace(agent) : NULL;
	g_autofree gchar *joined = NULL;
	g_autofree gchar *workspace_real = NULL;
	gchar real[PATH_MAX];

	if (workspace == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		                    "you have no workspace to read a picture from");
		return NULL;
	}

	joined = g_path_is_absolute(path) ? g_strdup(path)
	                                  : g_build_filename(workspace, path, NULL);

	if (realpath(joined, real) == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s: %s", path, g_strerror(errno));
		return NULL;
	}

	{
		gchar ws[PATH_MAX];

		if (realpath(workspace, ws) != NULL)
			workspace_real = g_strdup(ws);
	}

	if (workspace_real != NULL &&
	    g_str_has_prefix(real, workspace_real) &&
	    real[strlen(workspace_real)] == '/') {
		*root_out = g_steal_pointer(&workspace_real);
		return g_strdup(real);
	}

	if (self->exchange != NULL) {
		gchar ex[PATH_MAX];
		const gchar *root = clawt_exchange_get_root(self->exchange);

		if (root != NULL && realpath(root, ex) != NULL &&
		    g_str_has_prefix(real, ex) && real[strlen(ex)] == '/') {
			/* the exchange's own rule: read anywhere in it */
			g_autofree gchar *checked = clawt_exchange_resolve(
				self->exchange, agent_id, real + strlen(ex) + 1, FALSE, error);

			if (checked != NULL)
				*root_out = g_strdup(ex);
			return g_steal_pointer(&checked);
		}
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
	            "%s is outside your workspace and the exchange, so it is "
	            "not sent", path);
	return NULL;
}

/* ── Where results go ────────────────────────────────────────────── */

/* A job id as one safe path segment. */
static gchar *
job_segment(
	const gchar *job_id
){
	gchar *safe = g_strdup(job_id != NULL ? job_id : "job");
	gchar *p;

	for (p = safe; *p != '\0'; p++) {
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
			*p = '-';
	}
	if (*safe == '\0' || *safe == '-')
		*safe = 'j';

	return safe;
}

/*
 * `<exchange>/<agent>/media/<job>/`, made 0700, or the workspace's
 * `media/<job>/` for an agent the exchange is not offered to.
 */
static gchar *
results_dir(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	const gchar  *job_id,
	gchar       **root,
	gboolean     *follow,
	GError      **error
){
	g_autofree gchar *segment = job_segment(job_id);
	g_autofree gchar *base = NULL;
	gchar *dir;

	*follow = FALSE;

	if (self->exchange != NULL) {
		ClawtAgentConfig *agent = clawt_config_get_agent(self->config, agent_id);

		if (agent != NULL &&
		    clawt_agent_config_get_boolean(agent, "computer.exchange"))
			base = clawt_exchange_resolve(self->exchange, agent_id, agent_id,
			                              TRUE, NULL);
	}

	if (base == NULL) {
		ClawtAgentConfig *agent = clawt_config_get_agent(self->config, agent_id);

		base = agent != NULL ? clawt_agent_config_get_workspace(agent) : NULL;
		*follow = agent != NULL && clawt_agent_config_follows_links(agent);
	}

	if (base == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		                    "there is nowhere to save the results");
		return NULL;
	}

	dir = g_build_filename(base, "media", segment, NULL);
	if (!clawt_ensure_dir(base, 0700, error) ||
	    !clawt_beneath_mkdir(base, dir, *follow, 0700, error)) {
		g_free(dir);
		return NULL;
	}

	*root = g_steal_pointer(&base);
	return dir;
}

/* ── Saving a finished job ───────────────────────────────────────── */

static void fetch_next(MediaCall *call);

/*
 * Whether @agent_id's computer has the exchange mounted at
 * CLAWT_EXCHANGE_MOUNT_POINT: the question the daemon asks before it
 * mounts it (clawt_computer_type_shares_host_paths()), read from config.
 */
static gboolean
agent_mounts_exchange(
	ClawtDaemon *self,
	const gchar *agent_id
){
	ClawtAgentConfig *agent = clawt_config_get_agent(self->config, agent_id);
	const gchar *nick;
	gint type = 0;

	if (agent == NULL || !clawt_agent_config_get_boolean(agent, "computer.exchange"))
		return FALSE;
	nick = clawt_agent_config_get_string(agent, "computer.type");
	if (nick == NULL || !clawt_enum_from_nick(CLAWT_TYPE_COMPUTER_TYPE, nick, &type))
		return FALSE;
	return clawt_computer_type_shares_host_paths((ClawtComputerType)type);
}

/* What the job cost, as a note says it, for provenance and the reply. */
static gchar *
cost_text(
	AiMediaJob *job
){
	gint64 micros = ai_media_job_get_cost_micro_usd(job);
	gint64 credits = ai_media_job_get_credits(job);

	if (micros >= 0)
		return g_strdup_printf("$%.4f", (gdouble)micros / 1e6);
	if (credits >= 0)
		return g_strdup_printf("%" G_GINT64_FORMAT " %s", credits,
		                       credits == 1 ? "credit" : "credits");

	return NULL;
}

static void
finish_saving(
	MediaCall *call
){
	ClawtDaemon *self = call->daemon;
	g_autofree gchar *cost = cost_text(call->job);
	g_autofree gchar *provenance = NULL;
	g_autofree gchar *prov_path = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	g_autofree gchar *output_text = NULL;
	JsonNode *output;
	const gchar *status = ai_media_job_get_provider_status(call->job);
	JsonObject *record;
	gboolean nothing;
	guint i;

	/*
	 * A failure only when results were named and none arrived.  A job
	 * that names none and answers in its output (object-select), or
	 * names none and says nothing (object-dismiss), is not one: it used
	 * to be reported as an error for having no files.
	 */
	nothing = call->files->len == 0 && call->names != NULL &&
	          call->names[0] != NULL;

	/*
	 * What is not a file: a printability verdict, a rigging check's
	 * reasons, the ids object-select made, a song's id and loop points.
	 * ai-glib keeps it as the service wrote it; it is saved beside the
	 * files and shown below, since only saving named results left
	 * print-analyze, rig-check and object-select with nothing to say.
	 */
	output = ai_media_job_get_output(call->job);
	if (output != NULL && !JSON_NODE_HOLDS_NULL(output)) {
		g_autofree gchar *output_path = g_build_filename(call->dir,
		                                                 "output.json", NULL);

		output_text = json_to_string(output, TRUE);
		write_file_queued(call->root, call->follow, output_path,
		                  g_strdup(output_text), "the output",
		                  call->agent_id);
		g_ptr_array_add(call->files, g_strdup("output.json"));
	}

	provenance = clawt_media_provenance(call->service, call->operation,
	                                    call->prompt, call->job_id, cost,
	                                    call->files);
	prov_path = g_build_filename(call->dir, "provenance.yaml", NULL);
	write_file_queued(call->root, call->follow, prov_path,
	                  g_steal_pointer(&provenance), "provenance",
	                  call->agent_id);

	/* What it cost, where the daily caps read it, once per job. */
	record = job_record(self, call->service, call->job_id);
	state_dir = clawt_config_agent_state_dir(self->config, call->agent_id);
	if (record != NULL && !json_object_has_member(record, "saved") &&
	    state_dir != NULL) {
		SpendJob *job = g_new0(SpendJob, 1);

		g_weak_ref_init(&job->daemon, self);
		job->context = g_main_context_ref(self->main_context != NULL
			? self->main_context : g_main_context_default());
		job->agent_id = g_strdup(call->agent_id);
		job->path = clawt_media_spend_path(state_dir);
		job->service = g_strdup(call->service);
		job->operation = g_strdup(call->operation);
		job->job_id = g_strdup(call->job_id);
		job->micro_usd = ai_media_job_get_cost_micro_usd(call->job);
		job->credits = ai_media_job_get_credits(call->job);

		/* appended on the writer; the caps are told once it is there */
		clawt_store_writer_push(spend_job_run, job, NULL);
	}
	if (record != NULL) {
		json_object_set_string_member(record, "saved", call->dir);
		jobs_save(self);
	}

	g_string_append_printf(text, "%s job %s is done%s%s. Saved to %s:\n",
	                       clawt_media_service_label(call->service),
	                       call->job_id, cost != NULL ? ", costing " : "",
	                       cost != NULL ? cost : "", call->dir);
	for (i = 0; i < call->files->len; i++)
		g_string_append_printf(text, "- %s\n",
		                       (const gchar *)g_ptr_array_index(call->files, i));
	g_string_append(text, "- provenance.yaml (where it came from, and the "
	                      "service's terms)\n");
	/*
	 * The service's own id for what was made, which the next step needs:
	 * Meshy's input_task_id / rig_task_id is the last task, PixelLab's
	 * character_id the object.  Ids are `<operation>:<...>` in ai-glib.
	 */
	{
		const gchar *id = call->poll_id != NULL ? call->poll_id : call->job_id;
		g_auto(GStrv) parts = g_strsplit(id, ":", -1);
		guint n = g_strv_length(parts);

		if (g_strcmp0(call->service, "meshy") == 0 && n >= 2)
			g_string_append_printf(text, "Meshy task id, for input_task_id or "
			                       "rig_task_id in a next step: %s\n",
			                       parts[n - 1]);
		else if (g_strcmp0(call->service, "pixellab") == 0 && n >= 2 &&
		         g_str_has_prefix(call->operation != NULL ? call->operation
		                                                  : "", "character"))
			g_string_append_printf(text, "PixelLab character id, for "
			                       "character_id in a next step: %s\n",
			                       parts[1]);
		else if (g_strcmp0(call->service, "pixellab") == 0 && n >= 2 &&
		         g_strcmp0(parts[1], "-") != 0 &&
		         g_str_has_prefix(call->operation != NULL ? call->operation
		                                                  : "", "object-"))
			g_string_append_printf(text, "PixelLab object id, for "
			                       "object_id in a next step: %s\n",
			                       parts[1]);
	}

	if (output_text != NULL) {
		/* bounded: the whole of it is in output.json */
		gsize limit = 4000;
		gboolean cut = strlen(output_text) > limit;

		if (cut) {
			gchar *head = clawt_utf8_cap(output_text, limit);

			g_free(output_text);
			output_text = head;
		}
		g_string_append_printf(text, "The service's answer (output.json)%s:\n"
		                       "%s%s\n", cut ? ", cut short here" : "",
		                       output_text, cut ? "..." : "");
	}

	/*
	 * A finished job can still be waiting for somebody: PixelLab's
	 * object-1 can end as a review of candidates, and object-expand
	 * as a review of the proposed directions.  Nothing happens to
	 * either until the agent chooses, so it is told how.
	 */
	if (g_strcmp0(status, "review") == 0 ||
	    g_strcmp0(status, "review-expansion") == 0) {
		g_auto(GStrv) parts = g_strsplit(call->poll_id != NULL ? call->poll_id
		                                 : call->job_id, ":", -1);
		const gchar *object_id = g_strv_length(parts) >= 2 &&
		                         g_strcmp0(parts[1], "-") != 0
		                         ? parts[1] : "<the object's id>";

		if (g_strcmp0(status, "review") == 0)
			g_string_append_printf(text, "PixelLab is waiting for a choice "
			                       "(review): the candidate-N files are "
			                       "candidates, not objects yet. Keep some "
			                       "with clawtilla_pixellab_generate, "
			                       "operation object-select, params "
			                       "{\"object_id\": \"%s\", \"indices\": "
			                       "[N, ...]} -- each kept one becomes an "
			                       "object of its own -- or delete them all "
			                       "with operation object-dismiss, params "
			                       "{\"object_id\": \"%s\"}.\n",
			                       object_id, object_id);
		else
			g_string_append_printf(text, "PixelLab is waiting for a choice "
			                       "(review-expansion): these directions are "
			                       "only proposed, and the object is "
			                       "unchanged. Keep them with "
			                       "clawtilla_pixellab_generate, operation "
			                       "object-select, params {\"object_id\": "
			                       "\"%s\"} (no indices), or discard them "
			                       "with operation object-dismiss, params "
			                       "{\"object_id\": \"%s\"}.\n",
			                       object_id, object_id);
	}

	if (call->failures != NULL)
		g_string_append_printf(text, "Not saved: %s\n", call->failures);
	/*
	 * The guest spelling only for an agent whose computer has the
	 * exchange mounted, and said as what it is: the path above is the one
	 * its own tools read.  Offered to an agent with no computer at all,
	 * "inside a computer it is under /mnt/..." was the path it reported
	 * back, and nothing exists there.
	 */
	if (self->exchange != NULL && g_str_has_prefix(call->dir,
	        clawt_exchange_get_root(self->exchange)) &&
	    agent_mounts_exchange(self, call->agent_id))
		g_string_append_printf(text, "A command run in your computer "
		                       "(clawtilla_computer_exec) sees it as %s%s; "
		                       "your own tools read the path above.\n",
		                       CLAWT_EXCHANGE_MOUNT_POINT,
		                       call->dir + strlen(clawt_exchange_get_root(
		                           self->exchange)));

	if (call->files->len == 0 && output_text == NULL && !nothing)
		g_string_append(text, "It made no files and gave no answer: there "
		                      "was nothing to save.\n");

	answer(call, text->str, nothing);
}

/* One fetched result, written on a worker. */
typedef struct {
	MediaCall *call;
	gchar     *file_name;
	gchar     *root;      /* MediaCall's */
	gboolean   follow;
	gchar     *path;
	GBytes    *bytes;
} KeepJob;

static void
keep_job_free(gpointer data)
{
	KeepJob *job = data;

	g_free(job->file_name);
	g_free(job->root);
	g_free(job->path);
	g_bytes_unref(job->bytes);
	g_free(job);
}

static void
keep_thread(GTask *task, gpointer source, gpointer data,
            GCancellable *cancellable)
{
	KeepJob *job = data;
	GError *error = NULL;
	gsize size = 0;
	gconstpointer bytes = g_bytes_get_data(job->bytes, &size);

	(void)source;
	(void)cancellable;

	if (!clawt_beneath_write(job->root, job->path, job->follow, bytes,
	                         (gssize)size, 0600, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/* Back on the loop: the result recorded, and the next one fetched. */
static void
on_kept(GObject *source, GAsyncResult *result, gpointer data)
{
	KeepJob *job = g_task_get_task_data(G_TASK(result));
	MediaCall *call = job->call;
	g_autoptr(GError) error = NULL;
	gsize size = g_bytes_get_size(job->bytes);

	(void)source;
	(void)data;

	if (!g_task_propagate_boolean(G_TASK(result), &error)) {
		g_autofree gchar *was = call->failures;

		call->failures = g_strdup_printf("%s%s%s (%s)", was != NULL ? was : "",
		                                 was != NULL ? ", " : "",
		                                 job->file_name, error->message);
	} else {
		g_ptr_array_add(call->files, g_strdup(job->file_name));

		/* The first small PNG is shown to the agent as well as saved. */
		if (call->preview == NULL && g_str_has_suffix(job->file_name, ".png") &&
		    size <= 1024 * 1024)
			call->preview = g_bytes_ref(job->bytes);
	}

	call->at++;
	fetch_next(call);
}

/*
 * Writes one fetched result into the job's directory, on a worker, and
 * goes on to the next: a result is up to 200 MB, and the write held the
 * daemon's loop for all of it (VENTURE #772).
 */
static void
keep_result(
	MediaCall   *call,
	const gchar *file_name,
	GBytes      *bytes
){
	ClawtDaemon *self = call->daemon;
	KeepJob *job = g_new0(KeepJob, 1);
	g_autoptr(GTask) task = NULL;

	job->call = call;
	job->file_name = g_strdup(file_name);
	job->root = g_strdup(call->root);
	job->follow = call->follow;
	job->path = g_build_filename(call->dir, file_name, NULL);
	job->bytes = g_bytes_ref(bytes);

	g_main_context_push_thread_default(self->main_context);
	task = g_task_new(NULL, NULL, on_kept, NULL);
	g_main_context_pop_thread_default(self->main_context);
	g_task_set_task_data(task, job, keep_job_free);
	g_task_run_in_thread(task, keep_thread);
}

static void
note_failure(
	MediaCall   *call,
	const gchar *file_name,
	const gchar *why
){
	g_autofree gchar *was = call->failures;

	call->failures = g_strdup_printf("%s%s%s (%s)", was != NULL ? was : "",
	                                 was != NULL ? ", " : "", file_name, why);
}

static void
on_result_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	MediaCall *call = data;
	const gchar *name = call->names[call->at];
	g_autofree gchar *file_name = clawt_media_file_name(name,
		ai_media_job_get_result_url(call->job, name));
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = ai_media_generator_download_finish(
		AI_MEDIA_GENERATOR(source), result, &error);

	if (bytes == NULL)
		note_failure(call, file_name, error->message);
	else if (g_bytes_get_size(bytes) > clawt_media_max_bytes_for(file_name))
		note_failure(call, file_name, "larger than a result may be");
	else {
		/* written on a worker, which goes on to the next */
		keep_result(call, file_name, bytes);
		return;
	}

	call->at++;
	fetch_next(call);
}

static void
on_result_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	MediaCall *call = data;
	const gchar *name = call->names[call->at];
	g_autofree gchar *file_name = clawt_media_file_name(name,
		ai_media_job_get_result_url(call->job, name));
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = clawt_mcp_http_send_bounded_finish(result, &error);
	guint status = call->message != NULL
		? soup_message_get_status(call->message) : 0;

	(void)source;
	g_clear_object(&call->message);

	/*
	 * The body comes back whatever the status, so a 401 or a 404 page
	 * was saved as the result it stood in for.
	 */
	if (bytes == NULL)
		note_failure(call, file_name, error->message);
	else if (!SOUP_STATUS_IS_SUCCESSFUL(status)) {
		g_autofree gchar *why = g_strdup_printf("the server answered HTTP %u",
		                                        status);

		note_failure(call, file_name, why);
	} else {
		/* written on a worker, which goes on to the next */
		keep_result(call, file_name, bytes);
		return;
	}

	call->at++;
	fetch_next(call);
}

/* The client's API base URL, when it says one (`base-url`). */
static gchar *
client_base_url(
	AiMediaGenerator *client
){
	gchar *base_url = NULL;

	if (g_object_class_find_property(G_OBJECT_GET_CLASS(client),
	                                 "base-url") != NULL)
		g_object_get(client, "base-url", &base_url, NULL);
	return base_url;
}

/* http to this machine's own loopback: what a test server or a local proxy is. */
static gboolean
url_is_loopback_http(
	const gchar *url
){
	g_autoptr(GUri) uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	const gchar *host = uri != NULL ? g_uri_get_host(uri) : NULL;
	g_autoptr(GInetAddress) address = NULL;

	if (host == NULL || g_strcmp0(g_uri_get_scheme(uri), "http") != 0)
		return FALSE;
	if (g_ascii_strcasecmp(host, "localhost") == 0)
		return TRUE;
	address = g_inet_address_new_from_string(host);
	return address != NULL && g_inet_address_get_is_loopback(address);
}

/* Whether only the account's key opens the result at @url. */
static gboolean
result_needs_key(
	AiMediaGenerator *client,
	const gchar      *service,
	const gchar      *url
){
	g_autofree gchar *base_url = client_base_url(client);

	return clawt_media_result_needs_key(service, base_url, url);
}

/*
 * The request for one result, or %NULL with why not.
 *
 * Almost every result is public storage: https only, no credential, and
 * a redirect followed as anywhere else.  The one exception is a result
 * only the account's key opens -- a PixelLab object's sprite sheet,
 * `<base-url>/objects/<id>/spritesheet` (clawt_media_result_needs_key()):
 * fetched anonymously it was a 401 every time.  It carries the key the
 * daemon reads for that service (media_token(), the same reading the
 * client is built from), as the `Authorization: Bearer` header ai-glib
 * sends PixelLab, and nowhere else; it is built as carrying a
 * credential, so a redirect is refused rather than followed with the
 * header on it (clawt_http_message_new()).  It goes through the same
 * bounded read as every other link: ai-glib's own download reads a
 * reply whole, and a cap checked after that is a check on memory
 * already spent.  Its base URL is the client's, which the integration
 * allows to be https or this machine's loopback.
 */
static SoupMessage *
result_message(
	ClawtDaemon       *self,
	AiMediaGenerator  *client,
	const gchar       *service,
	const gchar       *agent_id,
	const gchar       *url,
	GError           **error
){
	gboolean keyed = result_needs_key(client, service, url);
	SoupMessage *message;
	gchar *token;
	gchar *header;

	if (!g_str_has_prefix(url, "https://") &&
	    !(keyed && url_is_loopback_http(url))) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		                    "not an https link");
		return NULL;
	}

	message = clawt_http_message_new("GET", url, keyed
	                                 ? CLAWT_HTTP_CARRIES_CREDENTIALS
	                                 : CLAWT_HTTP_NO_CREDENTIALS);
	if (message == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the link cannot be parsed");
		return NULL;
	}
	if (!keyed)
		return message;

	token = media_token(self, agent_id, service, error);
	if (token == NULL) {
		g_object_unref(message);
		return NULL;
	}
	header = g_strconcat("Bearer ", token, NULL);
	soup_message_headers_replace(soup_message_get_request_headers(message),
	                             "Authorization", header);
	wipe_token(header);
	wipe_token(token);
	return message;
}

/*
 * The next result: a `data:` URL is decoded by the client that made it
 * (no network); anything else is fetched as result_message() builds it
 * -- https, no credential, unless it is the one kind only the key opens
 * -- and refused past its cap while it is read.
 */
static void
fetch_next(
	MediaCall *call
);

/* The key a result needs has answered; a stop leaves it to say why not. */
static void
on_result_key(
	ClawtDaemon *self,
	gboolean     stopped,
	gpointer     data
){
	MediaCall *call = data;

	(void)self;

	if (stopped) {
		answer(call, "The daemon was stopped.", TRUE);
		return;
	}
	fetch_next(call);
}

static void
fetch_next(
	MediaCall *call
){
	ClawtDaemon *self = call->daemon;
	const gchar *name;
	const gchar *url;
	g_autofree gchar *file_name = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GError) error = NULL;

	if (call->names == NULL || call->names[call->at] == NULL) {
		finish_saving(call);
		return;
	}

	name = call->names[call->at];
	url = ai_media_job_get_result_url(call->job, name);
	file_name = clawt_media_file_name(name, url);

	if (url == NULL) {
		call->at++;
		fetch_next(call);
		return;
	}

	if (result_needs_key(call->client, call->service, url)) {
		g_autoptr(ClawtSecretRef) ref = key_ref(self, call->agent_id,
		                                        call->service);

		if (!clawt_daemon_secret_is_ready(self, ref)) {
			clawt_daemon_secret_ask(self, ref, call->service, on_result_key,
			                        call);
			return;
		}
	}

	g_main_context_push_thread_default(self->main_context);

	/* a data: URL is decoded by the client that made it, no network */
	if (g_str_has_prefix(url, "data:")) {
		ai_media_generator_download_async(call->client, url, NULL,
		                                  on_result_decoded, call);
		g_main_context_pop_thread_default(self->main_context);
		return;
	}

	message = result_message(self, call->client, call->service, call->agent_id,
	                         url, &error);
	if (message == NULL) {
		g_main_context_pop_thread_default(self->main_context);
		note_failure(call, file_name, error->message);
		call->at++;
		fetch_next(call);
		return;
	}

	if (self->media_session == NULL)
		self->media_session = clawt_http_session_new();

	g_set_object(&call->message, message);
	clawt_mcp_http_send_bounded_async(self->media_session, message,
	                                  clawt_media_max_bytes_for(file_name),
	                                  NULL, on_result_fetched, call);
	g_main_context_pop_thread_default(self->main_context);
}

/* Saves every named result of a finished job, then answers. */
static void
save_job(
	MediaCall  *call,
	AiMediaJob *job
){
	g_autoptr(GError) error = NULL;
	const gchar * const *names = ai_media_job_get_result_names(job);

	call->job = g_object_ref(job);
	call->dir = results_dir(call->daemon, call->agent_id, call->job_id,
	                        &call->root, &call->follow, &error);
	if (call->dir == NULL) {
		answer(call, error->message, TRUE);
		return;
	}

	call->names = g_strdupv((gchar **)names);
	call->at = 0;
	call->files = g_ptr_array_new_with_free_func(g_free);
	fetch_next(call);
}

/* ── The tools ───────────────────────────────────────────────────── */

/* A job seen again: done and saved, still going, or failed. */
static void
on_polled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	MediaCall *call = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMediaJob) job = ai_media_generator_poll_finish(
		AI_MEDIA_GENERATOR(source), result, &error);
	g_autofree gchar *text = NULL;

	if (job == NULL) {
		text = g_strdup_printf("%s could not say how job %s is doing: %s",
		                       clawt_media_service_label(call->service),
		                       call->job_id, error->message);
		answer(call, text, TRUE);
		return;
	}

	/*
	 * A job can change its id as it goes -- Meshy's text-to-3d becomes
	 * <preview>:<refine> once the refine starts, and only the newer id
	 * resumes in a fresh process -- so the newest is kept beside the one
	 * the agent was given.
	 */
	if (ai_media_job_get_id(job) != NULL &&
	    g_strcmp0(ai_media_job_get_id(job),
	              call->poll_id != NULL ? call->poll_id : call->job_id) != 0) {
		JsonObject *record = job_record(call->daemon, call->service,
		                                call->job_id);

		g_free(call->poll_id);
		call->poll_id = g_strdup(ai_media_job_get_id(job));
		if (record != NULL) {
			json_object_set_string_member(record, "latest", call->poll_id);
			jobs_save(call->daemon);
		}
	}

	switch (ai_media_job_get_state(job)) {
	case AI_MEDIA_JOB_STATE_DONE:
		save_job(call, job);
		return;
	case AI_MEDIA_JOB_STATE_FAILED:
	case AI_MEDIA_JOB_STATE_CANCELLED:
		text = g_strdup_printf("%s job %s %s: %s",
		                       clawt_media_service_label(call->service),
		                       call->job_id,
		                       ai_media_job_get_state(job) ==
		                           AI_MEDIA_JOB_STATE_FAILED
		                       ? "failed" : "was cancelled",
		                       ai_media_job_get_error_message(job) != NULL
		                       ? ai_media_job_get_error_message(job)
		                       : "the service gave no reason");
		answer(call, text, TRUE);
		return;
	case AI_MEDIA_JOB_STATE_QUEUED:
	case AI_MEDIA_JOB_STATE_RUNNING:
		break;
	}

	text = g_strdup_printf("%s job %s is %s%s%s. Check again with %s in a "
	                       "minute or two -- or finish this turn and come "
	                       "back to it.",
	                       clawt_media_service_label(call->service),
	                       call->job_id,
	                       ai_media_job_get_state(job) ==
	                           AI_MEDIA_JOB_STATE_QUEUED ? "queued" : "running",
	                       ai_media_job_get_provider_status(job) != NULL
	                       ? " -- " : "",
	                       ai_media_job_get_provider_status(job) != NULL
	                       ? ai_media_job_get_provider_status(job) : "",
	                       call->tool);
	answer(call, text, FALSE);
}

static void
poll_job(
	MediaCall *call
){
	g_main_context_push_thread_default(call->daemon->main_context);
	ai_media_generator_poll_async(call->client,
	                              call->poll_id != NULL ? call->poll_id
	                                                    : call->job_id,
	                              NULL, on_polled, call);
	g_main_context_pop_thread_default(call->daemon->main_context);
}

static void
on_submitted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	MediaCall *call = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *job_id = ai_media_generator_submit_finish(
		AI_MEDIA_GENERATOR(source), result, &error);
	g_autofree gchar *job_tool = NULL;

	if (job_id == NULL) {
		g_autofree gchar *text = g_strdup_printf("%s refused it: %s",
			clawt_media_service_label(call->service), error->message);

		answer(call, text, TRUE);
		return;
	}

	call->job_id = g_steal_pointer(&job_id);
	job_remember(call->daemon, call->service, call->job_id, call->agent_id,
	             call->operation, call->prompt);

	/*
	 * Looked at once at once: PixelLab's pictures are done at submit,
	 * and saving them now is the whole answer.  Anything still running
	 * answers with the id and the tool to check it with.
	 */
	job_tool = g_strdup_printf("clawtilla_%s_job", call->service);
	g_free(call->tool);
	call->tool = g_steal_pointer(&job_tool);
	poll_job(call);
}

static void
on_cancelled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	MediaCall *call = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	if (!ai_media_generator_cancel_finish(AI_MEDIA_GENERATOR(source), result,
	                                      &error)) {
		text = g_strdup_printf("Job %s was not cancelled: %s", call->job_id,
		                       error->message);
		answer(call, text, TRUE);
		return;
	}

	text = g_strdup_printf("Job %s is cancelled.", call->job_id);
	answer(call, text, FALSE);
}

static void
on_balance(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	MediaCall *call = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	if (AI_IS_MESHY_CLIENT(source)) {
		gint64 balance = 0;
		gint64 monthly = 0;
		gint64 permanent = 0;

		if (ai_meshy_client_balance_finish(AI_MESHY_CLIENT(source), result,
		                                   &balance, &monthly, &permanent,
		                                   &error))
			text = g_strdup_printf("Meshy: %" G_GINT64_FORMAT " credits left "
			                       "(%" G_GINT64_FORMAT " this month's, %"
			                       G_GINT64_FORMAT " kept).",
			                       balance, monthly, permanent);
	} else {
		gint64 micros = 0;
		gdouble generations = 0;
		gdouble total = 0;
		g_autofree gchar *status = NULL;

		if (ai_pixellab_client_balance_finish(AI_PIXELLAB_CLIENT(source),
		                                      result, &micros, &generations,
		                                      &total, &status, &error))
			text = (total > 0)
				? g_strdup_printf("PixelLab: $%.2f of credit, and %.0f of %.0f "
				                  "subscription generations left (%s).",
				                  (gdouble)micros / 1e6, generations, total,
				                  status != NULL ? status : "?")
				: g_strdup_printf("PixelLab: $%.2f of credit.",
				                  (gdouble)micros / 1e6);
	}

	if (text == NULL) {
		text = g_strdup_printf("%s did not say: %s",
		                       clawt_media_service_label(call->service),
		                       error != NULL ? error->message : "unknown");
		answer(call, text, TRUE);
		return;
	}

	answer(call, text, FALSE);
}

/* A string argument, or NULL. */
static const gchar *
argument(
	JsonObject  *arguments,
	const gchar *name
){
	if (arguments == NULL || !json_object_has_member(arguments, name))
		return NULL;
	if (json_node_get_value_type(json_object_get_member(arguments, name)) !=
	    G_TYPE_STRING)
		return NULL;

	return json_object_get_string_member(arguments, name);
}

static void
start_generate(
	MediaCall  *call,
	JsonObject *arguments
){
	ClawtDaemon *self = call->daemon;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMediaRequest) request = clawt_media_request_new(call->service,
	                                                            arguments, &error);
	JsonNode *images;

	if (request == NULL) {
		answer(call, error->message, TRUE);
		return;
	}

	call->operation = g_strdup(argument(arguments, "operation"));
	call->prompt = g_strdup(argument(arguments, "prompt"));

	/* Each picture read from where the agent may read, and nowhere else. */
	images = (arguments != NULL && json_object_has_member(arguments, "images"))
		? json_object_get_member(arguments, "images") : NULL;
	if (images != NULL && JSON_NODE_HOLDS_OBJECT(images)) {
		JsonObject *object = json_node_get_object(images);
		GList *members = json_object_get_members(object);
		ClawtAgentConfig *agent = clawt_config_get_agent(self->config,
		                                                 call->agent_id);
		gboolean follow = agent != NULL &&
		                  clawt_agent_config_follows_links(agent);
		GList *l;

		for (l = members; l != NULL; l = l->next) {
			const gchar *param = l->data;
			JsonNode *value = json_object_get_member(object, param);
			g_autofree gchar *real = NULL;
			g_autofree gchar *root = NULL;

			/*
			 * A list for a field that takes several (image_urls,
			 * reference_image_urls, style_images): one string per
			 * field could not fill those from paths at all.
			 */
			if (JSON_NODE_HOLDS_ARRAY(value)) {
				JsonArray *list = json_node_get_array(value);
				g_autoptr(GPtrArray) reals = g_ptr_array_new_with_free_func(g_free);
				g_autoptr(GPtrArray) roots = g_ptr_array_new_with_free_func(g_free);
				guint i;

				for (i = 0; i < json_array_get_length(list); i++) {
					JsonNode *one = json_array_get_element(list, i);
					gchar *checked;
					gchar *in = NULL;

					if (!JSON_NODE_HOLDS_VALUE(one) ||
					    json_node_get_value_type(one) != G_TYPE_STRING) {
						g_set_error(&error, CLAWT_ERROR,
						            CLAWT_ERROR_INVALID_ARGUMENT,
						            "images.%s[%u] must be a path", param, i);
						break;
					}
					checked = readable_path(self, call->agent_id,
					                        json_node_get_string(one), &in,
					                        &error);
					if (checked == NULL)
						break;
					g_ptr_array_add(roots, in);
					g_ptr_array_add(reals, checked);
				}
				if (error != NULL)
					break;
				g_ptr_array_add(reals, NULL);
				if (!clawt_media_request_add_images(call->service, request, param,
				        (const gchar * const *)roots->pdata,
				        (const gchar * const *)reals->pdata, follow, &error))
					break;
				continue;
			}

			if (!JSON_NODE_HOLDS_VALUE(value) ||
			    json_node_get_value_type(value) != G_TYPE_STRING) {
				g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				            "images.%s must be a path, or a list of paths",
				            param);
				break;
			}

			real = readable_path(self, call->agent_id,
			                     json_node_get_string(value), &root, &error);
			if (real == NULL ||
			    !clawt_media_request_add_image(call->service, request, param,
			                                   root, real, follow, &error))
				break;
		}

		g_list_free(members);
		if (error != NULL) {
			answer(call, error->message, TRUE);
			return;
		}
	}

	g_main_context_push_thread_default(self->main_context);
	ai_media_generator_submit_async(call->client, request, NULL, on_submitted,
	                                call);
	g_main_context_pop_thread_default(self->main_context);
}

static void
run_call(
	const gchar        *agent_id,
	const gchar        *tool,
	JsonObject         *arguments,
	ClawtMcpMediaReply  reply,
	gpointer            reply_data,
	gpointer            user_data
){
	ClawtDaemon *self = user_data;
	const gchar *service = clawt_media_service_for_tool(tool);
	g_autoptr(GError) error = NULL;
	MediaCall *call = g_new0(MediaCall, 1);

	call->daemon = g_object_ref(self);
	call->agent_id = g_strdup(agent_id);
	call->service = g_strdup(service);
	call->tool = g_strdup(tool);
	call->reply = reply;
	call->reply_data = reply_data;

	call->client = media_client(self, agent_id, service, &error);
	if (call->client == NULL) {
		answer(call, error->message, TRUE);
		return;
	}

	if (g_str_has_suffix(tool, "_generate")) {
		start_generate(call, arguments);
		return;
	}

	if (g_str_has_suffix(tool, "_balance")) {
		g_main_context_push_thread_default(self->main_context);
		if (AI_IS_MESHY_CLIENT(call->client))
			ai_meshy_client_balance_async(AI_MESHY_CLIENT(call->client), NULL,
			                              on_balance, call);
		else
			ai_pixellab_client_balance_async(AI_PIXELLAB_CLIENT(call->client),
			                                 NULL, on_balance, call);
		g_main_context_pop_thread_default(self->main_context);
		return;
	}

	/* _job and _cancel: only a job this agent started. */
	{
		const gchar *job_id = argument(arguments, "job_id");
		JsonObject *record = job_record(self, service, job_id);

		if (record == NULL ||
		    g_strcmp0(json_object_get_string_member_with_default(record,
		                  "agent", ""), agent_id) != 0) {
			answer(call, "There is no job by that id that you started.", TRUE);
			return;
		}

		call->job_id = g_strdup(job_id);
		call->poll_id = g_strdup(json_object_get_string_member_with_default(
			record, "latest", NULL));
		call->operation = g_strdup(json_object_get_string_member_with_default(
			record, "operation", ""));
		call->prompt = g_strdup(json_object_get_string_member_with_default(
			record, "prompt", NULL));

		if (g_str_has_suffix(tool, "_cancel")) {
			g_main_context_push_thread_default(self->main_context);
			ai_media_generator_cancel_async(call->client,
			                                call->poll_id != NULL
			                                ? call->poll_id : job_id,
			                                NULL, on_cancelled, call);
			g_main_context_pop_thread_default(self->main_context);
			return;
		}

		poll_job(call);
	}
}

/* A call waiting for its agent's key. */
typedef struct {
	gchar              *agent_id;
	gchar              *tool;
	JsonObject         *arguments;   /* owned, nullable */
	ClawtMcpMediaReply  reply;
	gpointer            reply_data;
} CallWait;

static void
on_call_key(
	ClawtDaemon *self,
	gboolean     stopped,
	gpointer     data
){
	CallWait *wait = data;

	if (stopped)
		wait->reply("The daemon was stopped.", NULL, TRUE, wait->reply_data);
	else
		run_call(wait->agent_id, wait->tool, wait->arguments, wait->reply,
		         wait->reply_data, self);

	g_free(wait->agent_id);
	g_free(wait->tool);
	g_clear_pointer(&wait->arguments, json_object_unref);
	g_free(wait);
}

/* The hook: the key first, when a program has to be run for it. */
static void
media_call(
	const gchar        *agent_id,
	const gchar        *tool,
	JsonObject         *arguments,
	ClawtMcpMediaReply  reply,
	gpointer            reply_data,
	gpointer            user_data
){
	ClawtDaemon *self = user_data;
	const gchar *service = clawt_media_service_for_tool(tool);
	g_autoptr(ClawtSecretRef) ref = key_ref(self, agent_id, service);
	CallWait *wait;

	if (has_client(self, agent_id, service) ||
	    clawt_daemon_secret_is_ready(self, ref)) {
		run_call(agent_id, tool, arguments, reply, reply_data, user_data);
		return;
	}

	wait = g_new0(CallWait, 1);
	wait->agent_id = g_strdup(agent_id);
	wait->tool = g_strdup(tool);
	wait->arguments = arguments != NULL ? json_object_ref(arguments) : NULL;
	wait->reply = reply;
	wait->reply_data = reply_data;
	clawt_daemon_secret_ask(self, ref, service, on_call_key, wait);
}

/* ── For the office ──────────────────────────────────────────────── */

/*
 * The client the office makes characters with: the key stored with
 * `clawtilla office api-key <service>` (secrets.dir/office/<service>.key),
 * else the first agent's binding of that service -- the account somebody
 * already gave the fleet.  The test seam stands in for both.
 */
AiMediaGenerator *
clawt_daemon_media_office_client(
	ClawtDaemon  *self,
	const gchar  *service,
	GError      **error
){
	const gchar *lender;
	gchar *key;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	if (self->media_client_factory != NULL)
		return self->media_client_factory(self, service);

	key = office_stored_key(self, service);
	if (key != NULL) {
		AiMediaGenerator *client;

		g_main_context_push_thread_default(self->main_context);
		client = g_strcmp0(service, "meshy") == 0
			? AI_MEDIA_GENERATOR(ai_meshy_client_new_with_api_key(key))
			: AI_MEDIA_GENERATOR(ai_pixellab_client_new_with_api_key(key));
		g_main_context_pop_thread_default(self->main_context);
		wipe_token(key);
		return client;
	}

	lender = office_lender(self, service);
	if (lender != NULL)
		return media_client(self, lender, service, error);

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
	            "no %s key: store one with `clawtilla office api-key %s`, or "
	            "bind a %s integration to an agent",
	            clawt_media_service_label(service), service, service);
	return NULL;
}

/* What the office's key for @service has to be asked for, or %NULL. */
static ClawtSecretRef *
office_wait_ref(
	ClawtDaemon *self,
	const gchar *service
){
	g_autoptr(ClawtSecretRef) ref = NULL;
	const gchar *lender;

	if (self->media_client_factory != NULL)
		return NULL;

	ref = key_ref(self, NULL, service);
	lender = ref != NULL ? office_lender(self, service) : NULL;
	if (lender == NULL || has_client(self, lender, service) ||
	    clawt_daemon_secret_is_ready(self, ref))
		return NULL;
	return g_steal_pointer(&ref);
}

gboolean
clawt_daemon_media_office_check(
	ClawtDaemon  *self,
	const gchar  *service,
	GError      **error
){
	g_autoptr(ClawtSecretRef) ref = NULL;
	g_autoptr(AiMediaGenerator) client = NULL;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	/*
	 * A `command:` key is taken at its word: finding out is what may wait,
	 * and the person is being asked a question now.  It is read when the
	 * work starts, and one that cannot be had is what that work reports.
	 */
	ref = office_wait_ref(self, service);
	if (ref != NULL)
		return TRUE;

	client = clawt_daemon_media_office_client(self, service, error);
	return client != NULL;
}

gboolean
clawt_daemon_media_office_wait(
	ClawtDaemon           *self,
	const gchar           *service,
	ClawtDaemonSecretFunc  func,
	gpointer               data
){
	g_autoptr(ClawtSecretRef) ref = NULL;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	ref = office_wait_ref(self, service);
	if (ref == NULL)
		return FALSE;

	clawt_daemon_secret_ask(self, ref, service, func, data);
	return TRUE;
}

/* An office fetch: its cap, and its request for the status. */
typedef struct {
	gsize             cap;
	SoupMessage      *message;   /* nullable: a data: URL has none */
	AiMediaGenerator *client;
	gchar            *url;
} OfficeFetch;

static void
office_fetch_free(
	gpointer data
){
	OfficeFetch *fetch = data;

	g_clear_object(&fetch->message);
	g_clear_object(&fetch->client);
	g_free(fetch->url);
	g_free(fetch);
}

static void
on_office_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	OfficeFetch *fetch = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	GBytes *bytes = AI_IS_MEDIA_GENERATOR(source)
		? ai_media_generator_download_finish(AI_MEDIA_GENERATOR(source), result,
		                                     &error)
		: clawt_mcp_http_send_bounded_finish(result, &error);

	if (bytes == NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else if (fetch->message != NULL &&
	         !SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(fetch->message))) {
		/* the body comes back whatever the status; an error page is not art */
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                        "the server answered HTTP %u",
		                        soup_message_get_status(fetch->message));
		g_bytes_unref(bytes);
	} else if (g_bytes_get_size(bytes) > fetch->cap) {
		/* a data: URL, decoded from a reply already held */
		g_bytes_unref(bytes);
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                        "the result is larger than one may be");
	} else
		g_task_return_pointer(task, bytes, (GDestroyNotify)g_bytes_unref);
	g_object_unref(task);
}

static const gchar *
service_of(
	AiMediaGenerator *client
){
	return AI_IS_PIXELLAB_CLIENT(client) ? "pixellab" : "meshy";
}

/* Starts the fetch @task (full) describes. */
static void
office_fetch_start(
	ClawtDaemon *self,
	GTask       *task
){
	OfficeFetch *fetch = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;

	g_main_context_push_thread_default(self->main_context);

	/*
	 * The same rules as an agent's results (result_message()): data:
	 * decoded, else https with no credential -- or the key, for the one
	 * kind only it opens, read as the office's client reads it -- and
	 * bounded while it is read.
	 */
	if (fetch->url != NULL && g_str_has_prefix(fetch->url, "data:")) {
		ai_media_generator_download_async(fetch->client, fetch->url, NULL,
		                                  on_office_fetched, task);
	} else if (fetch->url == NULL ||
	           (fetch->message = result_message(self, fetch->client,
	                service_of(fetch->client), NULL, fetch->url,
	                &error)) == NULL) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		                        "the result is not fetched: %s",
		                        error != NULL ? error->message : "no link");
		g_object_unref(task);
	} else {
		if (self->media_session == NULL)
			self->media_session = clawt_http_session_new();
		clawt_mcp_http_send_bounded_async(self->media_session, fetch->message,
		                                  fetch->cap, NULL, on_office_fetched,
		                                  task);
	}
	g_main_context_pop_thread_default(self->main_context);
}

static void
on_office_fetch_key(
	ClawtDaemon *self,
	gboolean     stopped,
	gpointer     data
){
	GTask *task = data;

	if (stopped) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
		                        "the daemon was stopped");
		g_object_unref(task);
		return;
	}
	office_fetch_start(self, task);
}

void
clawt_daemon_media_fetch_async(
	ClawtDaemon         *self,
	AiMediaGenerator    *client,
	const gchar         *url,
	gsize                max_bytes,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	OfficeFetch *fetch = g_new0(OfficeFetch, 1);

	g_main_context_push_thread_default(self->main_context);
	task = g_task_new(NULL, NULL, callback, user_data);
	g_main_context_pop_thread_default(self->main_context);
	fetch->cap = max_bytes;
	fetch->client = g_object_ref(client);
	fetch->url = g_strdup(url);
	g_task_set_task_data(task, fetch, office_fetch_free);

	if (url != NULL && result_needs_key(client, service_of(client), url)) {
		g_autoptr(ClawtSecretRef) ref = key_ref(self, NULL,
		                                        service_of(client));

		if (!clawt_daemon_secret_is_ready(self, ref)) {
			clawt_daemon_secret_ask(self, ref, service_of(client),
			                        on_office_fetch_key, task);
			return;
		}
	}
	office_fetch_start(self, task);
}

GBytes *
clawt_daemon_media_fetch_finish(
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── Wiring ──────────────────────────────────────────────────────── */

void
clawt_daemon_media_setup(
	ClawtDaemon *self
){
	static const ClawtMcpMediaHooks hooks = { media_available, media_call };

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->media_clients == NULL)
		self->media_clients = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                            g_free, g_object_unref);
	jobs_load(self);

	if (self->mcp_tools != NULL)
		clawt_mcp_tools_set_media_hooks(self->mcp_tools, &hooks, self, NULL);
}

/*
 * A client is kept under where its key is, so one made before a reload
 * went on using a key that had been taken away until the daemon was
 * restarted.  As clawt_daemon_search_forget().
 */
static gboolean
client_is_stale(
	gpointer key,
	gpointer client,
	gpointer user_data
){
	ClawtDaemon *self = user_data;
	g_auto(GStrv) parts = g_strsplit(key, "\x1f", 3);
	ClawtIntegrationBinding *binding;
	g_autoptr(ClawtSecretRef) ref = NULL;
	g_autofree gchar *now = NULL;

	if (g_object_get_data(G_OBJECT(client), KEY_FROM_COMMAND) == NULL)
		return TRUE;

	binding = media_binding(self, parts[0], parts[1]);
	if (binding == NULL)
		return TRUE;

	ref = clawt_integration_binding_get_secret(binding, "token");
	now = client_key(parts[0], parts[1],
	                 clawt_integration_binding_get_string(binding, "url"), ref);
	clawt_integration_binding_unref(binding);
	return g_strcmp0(now, key) != 0;
}

void
clawt_daemon_media_forget(
	ClawtDaemon *self,
	gboolean     commands
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->media_clients == NULL)
		return;

	if (commands)
		g_hash_table_remove_all(self->media_clients);
	else
		g_hash_table_foreach_remove(self->media_clients, client_is_stale, self);
}

void
clawt_daemon_media_teardown(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	/* The tools lose the hook before the clients it hands out go. */
	if (self->mcp_tools != NULL)
		clawt_mcp_tools_set_media_hooks(self->mcp_tools, NULL, NULL, NULL);
	g_clear_pointer(&self->media_clients, g_hash_table_unref);
	g_clear_pointer(&self->media_jobs, json_node_unref);
	g_clear_object(&self->media_session);
}

void
clawt_daemon_media_rename_agent(
	ClawtDaemon *self,
	const gchar *from,
	const gchar *to
){
	JsonObjectIter iter;
	JsonNode *record;
	gboolean changed = FALSE;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->media_jobs == NULL)
		return;

	/* A job is answered only to the agent that asked for it. */
	json_object_iter_init(&iter, json_node_get_object(self->media_jobs));
	while (json_object_iter_next(&iter, NULL, &record)) {
		JsonObject *job = JSON_NODE_HOLDS_OBJECT(record)
			? json_node_get_object(record) : NULL;

		if (job == NULL ||
		    g_strcmp0(json_object_get_string_member_with_default(job, "agent",
		                                                         NULL),
		              from) != 0)
			continue;
		json_object_set_string_member(job, "agent", to);
		changed = TRUE;
	}

	if (changed)
		jobs_save(self);
}
