/*
 * daemon-rehearsal.c - Run it for real, stub only what leaves
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #148.  A rehearsal runs a piece of work -- a brief, a routine,
 * a trigger with a sample payload, or a past task -- against throwaway
 * copies of the agents it involves.  Reads run for real; every call that
 * would reach outside the fleet is answered with a stub and recorded;
 * delegation reaches only copies.  What it produces is a report: every
 * call each copy made and what became of it, what each one concluded,
 * what changed in its workspace, and what it all cost.
 *
 * The judgement of a call lives with the tools (clawt-mcp-tools.c,
 * rehearsal_intercept()) and at policy.check (daemon-misc.c), both from
 * the outward classifier.  This file is what only the daemon can do:
 *
 * - make a copy: refused for a VM, a shared machine, a CLI that cannot be
 *   hooked and a machine without bubblewrap -- never run unconfined
 *   instead; its workspace cloned (reflinked where the filesystem can)
 *   into <state_dir>/rehearsals/<id>/<agent>/, its memories copied, its
 *   integrations dropped, its network narrowed to its model provider;
 * - start the work in a room of its own and know when it has settled;
 * - carry the live agent's connectors to the copy through a relay the
 *   daemon runs outside the copy's box, with every write stubbed there;
 * - charge its spend to rehearsal:<id>, and end it at its budget or its
 *   turn limit;
 * - write <state_dir>/rehearsals/<id>/report.json and a transcript per
 *   room, then remove the copies through clawt_remove_tree();
 * - sweep what a daemon that stopped mid-rehearsal left behind, and
 *   prune old reports after rehearsal.keep_days;
 * - answer rehearsal.* over IPC and the agent tool clawtilla_rehearse.
 */

#include "clawtilla.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <gio/gunixoutputstream.h>
#include <glib-unix.h>
#include <sqlite3.h>
#include <glib/gstdio.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"
#include "usage/clawt-usage-private.h"

#define REHEARSAL_DIR       "rehearsals"
#define REHEARSAL_SENDER    "rehearsal"
#define REHEARSAL_REPORT    "report.json"

/* What a report keeps of one rehearsal, at most. */
#define REHEARSAL_CALLS_MAX   (2000)
#define REHEARSAL_DIFF_MAX    (256 * 1024)
#define REHEARSAL_FILES_MAX   (400)

/*
 * The connector relays one copy keeps running for one connector, at
 * most.  Each CLI process the copy runs is a session of its own (a turn
 * can be a new process), so the oldest idle relay is stopped to make
 * room for a new session rather than the new one refused.
 */
#define REHEARSAL_RELAYS_PER_CONNECTOR (4)

/* How often old reports are pruned, after the sweep at start. */
#define REHEARSAL_PRUNE_SECONDS (3600)

/* ── One copy ─────────────────────────────────────────────────────── */

typedef struct {
	gchar      *live;        /* the live agent it stands in for */
	gchar      *copy;        /* its own id */
	gchar      *workspace;   /* the clone */
	gchar      *live_workspace;
	gchar      *computer;    /* host or container */
	GHashTable *manifest;    /* relative path -> "size:mtime" at clone */
	GStrv       logins;      /* the live CLI login it was given a copy of */
	gchar      *login_root;  /* where its own copies of them are */
} Copy;

static void
copy_free(Copy *copy)
{
	g_free(copy->live);
	g_free(copy->copy);
	g_free(copy->workspace);
	g_free(copy->live_workspace);
	g_free(copy->computer);
	g_clear_pointer(&copy->manifest, g_hash_table_unref);
	g_strfreev(copy->logins);
	g_free(copy->login_root);
	g_free(copy);
}

/* ── One connector relay, run for a copy outside its box ───────────── */

typedef struct _Rehearsal Rehearsal;

typedef struct {
	ClawtIpcPending *pending;  /* nullable: a notification has none */
	gchar           *id;       /* the request's id, as JSON text */
	gchar           *tool;     /* a tools/call's tool, for the report */
	gchar           *room;
	JsonObject      *arguments;
} PipeWait;

static void
pipe_wait_free(PipeWait *wait)
{
	g_free(wait->id);
	g_free(wait->tool);
	g_free(wait->room);
	g_clear_pointer(&wait->arguments, json_object_unref);
	g_free(wait);
}

typedef struct {
	ClawtDaemon       *daemon;       /* weak */
	gchar             *rehearsal_id;
	gchar             *copy;
	gchar             *connector;
	gchar             *key;
	GSubprocess       *process;
	GOutputStream     *to_server;
	GDataInputStream  *from_server;
	GCancellable      *cancellable;
	GPtrArray         *waiting;      /* PipeWait */
	gboolean           reading;
	gint64             used_at;      /* monotonic, its last request */
	/*
	 * What is still to be written to the relay, in order, and how many
	 * bytes that is (VENTURE #750).  One async write at a time.
	 */
	GQueue             outbox;       /* GBytes */
	gsize              outbox_bytes;
	gboolean           writing;
} Pipe;

static void
pipe_free(Pipe *pipe)
{
	guint i;

	g_cancellable_cancel(pipe->cancellable);

	for (i = 0; i < pipe->waiting->len; i++) {
		PipeWait *wait = g_ptr_array_index(pipe->waiting, i);

		if (wait->pending != NULL)
			clawt_ipc_pending_respond(wait->pending,
				clawt_ipc_error_new(
					clawt_ipc_pending_get_request(wait->pending),
					CLAWT_ERROR_FAILED,
					"the rehearsal's connector relay stopped"));
		wait->pending = NULL;
	}

	if (pipe->process != NULL)
		g_subprocess_force_exit(pipe->process);

	g_ptr_array_unref(pipe->waiting);
	g_queue_clear_full(&pipe->outbox, (GDestroyNotify)g_bytes_unref);
	g_clear_object(&pipe->to_server);
	g_clear_object(&pipe->from_server);
	g_clear_object(&pipe->process);
	g_clear_object(&pipe->cancellable);
	g_free(pipe->rehearsal_id);
	g_free(pipe->copy);
	g_free(pipe->connector);
	g_free(pipe->key);
	g_free(pipe);
}

/* ── One rehearsal ────────────────────────────────────────────────── */

struct _Rehearsal {
	ClawtDaemon *daemon;          /* weak */
	gchar       *id;
	gchar       *dir;
	gchar       *state;           /* running, finished, cancelled, ... */
	gchar       *reason;

	gchar       *source_kind;     /* brief, routine, trigger, task */
	gchar       *source_ref;      /* the routine, trigger or task id */
	gchar       *agent;           /* the live agent it began with */
	gchar       *prompt;
	gchar       *started_by;      /* "user" or an agent id */
	gchar       *notify_room;     /* where that agent asked from */
	gchar      **allowed;         /* nullable: any agent */

	gdouble      budget_usd;
	gint64       spent_micros;
	gint64       max_turns;
	gint64       turns;
	gint64       max_agents;
	gint64       created_at;
	gint64       finished_at;

	gchar       *root_task;
	gchar       *room;

	GPtrArray   *copies;          /* Copy */
	GPtrArray   *calls;           /* JsonObject, oldest first */
	guint        calls_dropped;
	GPtrArray   *notes;           /* gchar *, said in the report */
	GHashTable  *pipes;           /* key -> Pipe */

	gboolean     finishing;
	guint        save_source;

	/*
	 * Copies being cloned on a thread (VENTURE #416), by live agent: the
	 * CopyMaking is the task's, named here so a second ask waits for it.
	 * And why a clone that ran there did not go in, for a resolve that
	 * asks again on a route that cannot wait.
	 */
	GHashTable  *making;          /* live -> CopyMaking *, borrowed */
	GHashTable  *refused;         /* live -> gchar *why */
};

static void remove_source(ClawtDaemon *self, guint id);

static void
rehearsal_free(Rehearsal *r)
{
	if (r->save_source != 0)
		remove_source(r->daemon, r->save_source);

	g_hash_table_unref(r->pipes);
	g_hash_table_unref(r->making);
	g_hash_table_unref(r->refused);
	g_ptr_array_unref(r->copies);
	g_ptr_array_unref(r->calls);
	g_ptr_array_unref(r->notes);
	g_strfreev(r->allowed);
	g_free(r->id);
	g_free(r->dir);
	g_free(r->state);
	g_free(r->reason);
	g_free(r->source_kind);
	g_free(r->source_ref);
	g_free(r->agent);
	g_free(r->prompt);
	g_free(r->started_by);
	g_free(r->notify_room);
	g_free(r->root_task);
	g_free(r->room);
	g_free(r);
}

/* A source of ours, removed from the context it was attached to. */
static void
remove_source(ClawtDaemon *self, guint id)
{
	GSource *source = g_main_context_find_source_by_id(self->main_context, id);

	if (source != NULL)
		g_source_destroy(source);
}

static gboolean
rehearsal_is_running(Rehearsal *r)
{
	return g_strcmp0(r->state, "running") == 0 ||
	       g_strcmp0(r->state, "preparing") == 0;
}

static gchar *
rehearsal_root(ClawtDaemon *self)
{
	return g_build_filename(self->state_dir, REHEARSAL_DIR, NULL);
}

static Rehearsal *
find(ClawtDaemon *self, const gchar *id)
{
	if (self->rehearsals == NULL || id == NULL)
		return NULL;

	return g_hash_table_lookup(self->rehearsals, id);
}

static Copy *
copy_of_live(Rehearsal *r, const gchar *live)
{
	guint i;

	for (i = 0; i < r->copies->len; i++) {
		Copy *copy = g_ptr_array_index(r->copies, i);

		if (g_strcmp0(copy->live, live) == 0)
			return copy;
	}

	return NULL;
}

static Copy *
copy_named(Rehearsal *r, const gchar *copy_id)
{
	guint i;

	for (i = 0; i < r->copies->len; i++) {
		Copy *copy = g_ptr_array_index(r->copies, i);

		if (g_strcmp0(copy->copy, copy_id) == 0)
			return copy;
	}

	return NULL;
}

const gchar *
clawt_daemon_rehearsal_of(ClawtDaemon *self, const gchar *agent_id)
{
	ClawtAgentConfig *config;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	if (agent_id == NULL || self->config == NULL)
		return NULL;

	/*
	 * From the configuration, which only a scratch agent can claim it
	 * in: so the answer survives a reload and cannot be given by an
	 * agent's own file.
	 */
	config = clawt_config_get_agent(self->config, agent_id);

	return (config != NULL) ? clawt_agent_config_get_rehearsal_id(config)
	                        : NULL;
}

static Rehearsal *
rehearsal_of_agent(ClawtDaemon *self, const gchar *agent_id)
{
	return find(self, clawt_daemon_rehearsal_of(self, agent_id));
}

const gchar *
clawt_daemon_rehearsal_live_of(ClawtDaemon *self, const gchar *agent_id)
{
	Rehearsal *r;
	Copy *copy;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	r = rehearsal_of_agent(self, agent_id);
	copy = (r != NULL) ? copy_named(r, agent_id) : NULL;

	return (copy != NULL) ? copy->live : NULL;
}

/* ── The report ───────────────────────────────────────────────────── */

static void
add_string(JsonBuilder *builder, const gchar *name, const gchar *value)
{
	if (value == NULL)
		return;

	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value);
}

static void
add_int(JsonBuilder *builder, const gchar *name, gint64 value)
{
	json_builder_set_member_name(builder, name);
	json_builder_add_int_value(builder, value);
}

static void
add_double(JsonBuilder *builder, const gchar *name, gdouble value)
{
	json_builder_set_member_name(builder, name);
	json_builder_add_double_value(builder, value);
}

/*
 * What every listing shows: who, what, how far it got, what it cost.
 * @with_count is FALSE for the report, whose `calls` is the array of
 * calls: writing the count as well named one member twice, and the
 * array silently won.
 */
static void
add_summary(JsonBuilder *builder, Rehearsal *r, gboolean with_count)
{
	guint stubbed = 0;
	guint contained = 0;
	guint i;

	for (i = 0; i < r->calls->len; i++) {
		JsonObject *call = g_ptr_array_index(r->calls, i);
		const gchar *disposition = json_object_get_string_member_with_default(
			call, "disposition", NULL);

		if (g_strcmp0(disposition, "stub") == 0)
			stubbed++;
		else if (g_strcmp0(disposition, "contained") == 0)
			contained++;
	}

	add_string(builder, "id", r->id);
	add_string(builder, "state", r->state);
	add_string(builder, "reason", r->reason);
	json_builder_set_member_name(builder, "source");
	json_builder_begin_object(builder);
	add_string(builder, "kind", r->source_kind);
	add_string(builder, "id", r->source_ref);
	add_string(builder, "agent", r->agent);
	json_builder_end_object(builder);
	add_string(builder, "started_by", r->started_by);
	add_int(builder, "created_at", r->created_at);
	if (r->finished_at > 0)
		add_int(builder, "finished_at", r->finished_at);
	add_double(builder, "budget_usd", r->budget_usd);
	add_double(builder, "spent_usd", (gdouble)r->spent_micros / 1000000.0);
	add_int(builder, "turns", r->turns);
	add_int(builder, "max_turns", r->max_turns);
	add_int(builder, "max_agents", r->max_agents);
	add_int(builder, "agents", r->copies->len);
	if (with_count)
		add_int(builder, "calls", r->calls->len + r->calls_dropped);
	add_int(builder, "stubbed", stubbed);
	add_int(builder, "contained", contained);
	add_string(builder, "task", r->root_task);
	add_string(builder, "room", r->room);
}

/*
 * The whole report.  @final adds what is only read once it is over: the
 * tasks' conclusions, the ledger's steps and each workspace's diff.
 * The four arrays are taken (transfer full): set_array's extra reference
 * leaked each of them once per finished rehearsal.
 */
static JsonNode *
report_build(Rehearsal *r, JsonArray *conclusions, JsonArray *steps,
             JsonArray *diffs, JsonArray *transcripts)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	guint i;

	json_builder_begin_object(builder);
	add_string(builder, "kind", "clawtilla.rehearsal/1");
	add_summary(builder, r, FALSE);
	add_string(builder, "prompt", r->prompt);

	json_builder_set_member_name(builder, "allowed");
	if (r->allowed != NULL) {
		json_builder_begin_array(builder);
		for (i = 0; r->allowed[i] != NULL; i++)
			json_builder_add_string_value(builder, r->allowed[i]);
		json_builder_end_array(builder);
	} else {
		json_builder_add_null_value(builder);
	}

	json_builder_set_member_name(builder, "copies");
	json_builder_begin_array(builder);
	for (i = 0; i < r->copies->len; i++) {
		Copy *copy = g_ptr_array_index(r->copies, i);

		json_builder_begin_object(builder);
		add_string(builder, "agent", copy->live);
		add_string(builder, "copy", copy->copy);
		add_string(builder, "computer", copy->computer);
		add_string(builder, "workspace", copy->workspace);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	json_builder_set_member_name(builder, "calls");
	json_builder_begin_array(builder);
	for (i = 0; i < r->calls->len; i++) {
		JsonNode *node = json_node_new(JSON_NODE_OBJECT);

		json_node_set_object(node, g_ptr_array_index(r->calls, i));
		json_builder_add_value(builder, node);
	}
	json_builder_end_array(builder);
	if (r->calls_dropped > 0)
		add_int(builder, "calls_dropped", r->calls_dropped);

	json_builder_set_member_name(builder, "notes");
	json_builder_begin_array(builder);
	for (i = 0; i < r->notes->len; i++)
		json_builder_add_string_value(builder, g_ptr_array_index(r->notes, i));
	json_builder_end_array(builder);

#define ADD_ARRAY(name_, array_) \
	if ((array_) != NULL) { \
		JsonNode *node_ = json_node_new(JSON_NODE_ARRAY); \
		json_node_take_array(node_, (array_)); \
		json_builder_set_member_name(builder, (name_)); \
		json_builder_add_value(builder, node_); \
	}
	ADD_ARRAY("conclusions", conclusions)
	ADD_ARRAY("steps", steps)
	ADD_ARRAY("workspace_diffs", diffs)
	ADD_ARRAY("transcripts", transcripts)
#undef ADD_ARRAY

	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

static gboolean
write_json(const gchar *path, JsonNode *root, GError **error)
{
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autofree gchar *text = NULL;

	json_generator_set_root(generator, root);
	json_generator_set_pretty(generator, TRUE);
	text = json_generator_to_data(generator, NULL);

	return g_file_set_contents_full(path, text, -1,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0600,
	                                error);
}

/* The running report, written now: no conclusions or diffs yet. */
static void
rehearsal_save(Rehearsal *r)
{
	g_autoptr(JsonNode) root = report_build(r, NULL, NULL, NULL, NULL);
	g_autofree gchar *path = g_build_filename(r->dir, REHEARSAL_REPORT, NULL);
	g_autoptr(GError) error = NULL;

	if (!write_json(path, root, &error))
		g_warning("rehearsal %s: its report could not be written: %s",
		          r->id, error->message);
}

static gboolean
save_later_fired(gpointer data)
{
	Rehearsal *r = data;

	r->save_source = 0;
	rehearsal_save(r);
	return G_SOURCE_REMOVE;
}

/*
 * A source on the daemon's own context -- not the global default one,
 * which a daemon run on a context of its own never iterates.
 */
static guint
attach_on(ClawtDaemon *self, GSource *source, GSourceFunc func,
          gpointer data, GDestroyNotify destroy)
{
	guint id;

	g_source_set_callback(source, func, data, destroy);
	id = g_source_attach(source, self->main_context);
	g_source_unref(source);
	return id;
}

/* Saved within a second, once, however many calls arrive meanwhile. */
static void
rehearsal_save_later(Rehearsal *r)
{
	if (r->save_source == 0)
		r->save_source = attach_on(r->daemon, g_timeout_source_new_seconds(1),
		                           save_later_fired, r, NULL);
}

static void
emit(ClawtDaemon *self, const gchar *kind, Rehearsal *r, const gchar *extra_key,
     const gchar *extra_value)
{
	g_autoptr(ClawtEvent) event = NULL;

	if (self->bus == NULL)
		return;

	event = clawt_event_new(kind, r->id);
	clawt_event_set_detail(event, "state", r->state);
	if (r->agent != NULL)
		clawt_event_set_detail(event, "agent", r->agent);
	if (extra_key != NULL && extra_value != NULL)
		clawt_event_set_detail(event, extra_key, extra_value);
	clawt_event_bus_publish(self->bus, event);
}

/* ── Recording a call ─────────────────────────────────────────────── */

void
clawt_daemon_rehearsal_note_call(ClawtDaemon               *self,
                                 const gchar               *agent_id,
                                 const gchar               *room,
                                 const gchar               *tool,
                                 ClawtRehearsalDisposition  disposition,
                                 const gchar               *label,
                                 JsonObject                *arguments)
{
	Rehearsal *r;
	Copy *copy;
	JsonObject *call;
	const gchar *nick;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	r = rehearsal_of_agent(self, agent_id);
	if (r == NULL || tool == NULL)
		return;

	/*
	 * Nothing is recorded once the rehearsal is ending.  Its teardown
	 * still makes calls on a copy's behalf -- stopping a copy notifies
	 * the operator, which is contained -- and recording one after the
	 * report was written made the listing count a call the report did
	 * not have, and armed a save that wrote a running report, with no
	 * conclusions or diffs, over the finished one.  The call is still
	 * contained by whoever asked; only the record is refused.
	 */
	if (r->finishing)
		return;

	if (r->calls->len >= REHEARSAL_CALLS_MAX) {
		r->calls_dropped++;
		return;
	}

	copy = copy_named(r, agent_id);
	nick = clawt_enum_to_nick(CLAWT_TYPE_REHEARSAL_DISPOSITION, disposition);

	call = json_object_new();
	json_object_set_int_member(call, "at", g_get_real_time() / G_USEC_PER_SEC);
	json_object_set_string_member(call, "agent",
	                              copy != NULL ? copy->live : agent_id);
	json_object_set_string_member(call, "copy", agent_id);
	if (room != NULL)
		json_object_set_string_member(call, "room", room);
	json_object_set_string_member(call, "tool", tool);
	json_object_set_string_member(call, "disposition",
	                              nick != NULL ? nick : "run");
	if (label != NULL)
		json_object_set_string_member(call, "label", label);

	/*
	 * A connector's tool is judged by its name alone, which is the open
	 * question the report answers: every call judged that way is marked
	 * so, and the stubbed ones are the unknown names it would not run.
	 */
	if (g_str_has_prefix(tool, "mcp__") &&
	    !clawt_policy_native_is_clawtilla(tool))
		json_object_set_string_member(call, "judged", "by name");

	/*
	 * What it would have sent -- exactly, for a stub or a contained
	 * call, because that is the answer the report exists for -- with
	 * anything that looks like a secret redacted on the way to disk.
	 */
	if (arguments != NULL) {
		g_autoptr(JsonGenerator) generator = json_generator_new();
		g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *text = NULL;
		g_autofree gchar *redacted = NULL;

		json_node_set_object(node, arguments);
		json_generator_set_root(generator, node);
		text = json_generator_to_data(generator, NULL);
		redacted = clawt_redact_secrets(text);

		if (redacted != NULL &&
		    json_parser_load_from_data(parser, redacted, -1, NULL))
			json_object_set_member(call,
			                       disposition == CLAWT_REHEARSAL_RUN
			                           ? "arguments" : "would_have",
			                       json_node_copy(
			                           json_parser_get_root(parser)));
	}

	g_ptr_array_add(r->calls, call);
	emit(self, "rehearsal.step", r, "tool", tool);
	rehearsal_save_later(r);
}

/* ── Making a copy ────────────────────────────────────────────────── */

/* Whether bubblewrap can be run here: the daemon's, or a test's answer. */
static gboolean
bwrap_available(ClawtDaemon *self)
{
	if (self->rehearsal_bwrap_probe != NULL)
		return self->rehearsal_bwrap_probe();

	return clawt_agent_confine_available();
}

gboolean
clawt_daemon_rehearsal_can_copy(ClawtDaemon  *self,
                                const gchar  *agent_id,
                                gchar       **out_computer,
                                GError      **error)
{
	ClawtAgentConfig *live;
	ClawtComputerType type;
	const gchar *provider;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (out_computer != NULL)
		*out_computer = NULL;

	live = (agent_id != NULL && self->config != NULL)
		? clawt_config_get_agent(self->config, agent_id) : NULL;

	if (live == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "no agent '%s' to rehearse", agent_id != NULL ? agent_id
		                                                          : "?");
		return FALSE;
	}

	if (clawt_agent_config_get_rehearsal_id(live) != NULL ||
	    clawt_agent_config_is_scratch(live)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "'%s' is itself a throwaway copy; rehearse the agent it "
		            "stands for", agent_id);
		return FALSE;
	}

	/* Its CLI must be one whose own tools the policy hook sees. */
	provider = clawt_agent_config_get_string(live, "model.provider");
	if (!clawt_policy_provider_gates_native_tools(provider)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "'%s' runs %s, whose own tools (its shell, its edits) "
		            "clawtilla cannot hook, so a rehearsal could not see or "
		            "stub them; only a Claude Code agent can be rehearsed",
		            agent_id, provider != NULL ? provider : "an unknown CLI");
		return FALSE;
	}

	/* No unconfined rehearsal, ever: missing bwrap is a refusal. */
	if (!bwrap_available(self)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
		                    "bubblewrap (bwrap) is not installed, and a "
		                    "rehearsal's copy is never run unconfined");
		return FALSE;
	}

	if (clawt_agent_config_get_string(live, "computer.use") != NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "'%s' shares a machine with other agents "
		            "(computer.use), and a rehearsal cannot copy one",
		            agent_id);
		return FALSE;
	}

	type = (ClawtComputerType)clawt_agent_config_get_enum(live,
	                                                      "computer.type");

	switch (type) {
	case CLAWT_COMPUTER_NONE:
	case CLAWT_COMPUTER_HOST:
		if (out_computer != NULL)
			*out_computer = g_strdup("host");
		return TRUE;
	case CLAWT_COMPUTER_CONTAINER:
		if (out_computer != NULL)
			*out_computer = g_strdup("container");
		return TRUE;
	case CLAWT_COMPUTER_VM:
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "'%s' works in a VM, and a rehearsal does not copy one "
		            "in this version", agent_id);
		return FALSE;
	case CLAWT_COMPUTER_DISTROBOX:
	case CLAWT_COMPUTER_SSH:
	default:
		break;
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
	            "'%s' works on a %s computer, which shares a real machine a "
	            "rehearsal cannot copy", agent_id,
	            clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_TYPE, type) != NULL
	                ? clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_TYPE, type)
	                : "this kind of");
	return FALSE;
}

/* The copy's id: the rehearsal's, then the agent's, within 64 chars. */
static gchar *
copy_id_for(const gchar *rid, const gchar *live)
{
	g_autofree gchar *id = g_strdup_printf("%s-%s", rid, live);

	if (strlen(id) > 64)
		id[64] = '\0';

	return g_steal_pointer(&id);
}

/*
 * As deep as a manifest looks: each level holds a directory open, and the
 * workspace is the agent's to fill.
 */
#define MANIFEST_LEVELS (64)

/*
 * Each regular file under @dir, relative path -> "size:mtime".  Returns how
 * many directories were too deep to look into.
 */
static guint
manifest_walk(GHashTable *manifest, const gchar *root, const gchar *rel,
              guint depth)
{
	g_autofree gchar *dir = (rel != NULL) ? g_build_filename(root, rel, NULL)
	                                      : g_strdup(root);
	g_autoptr(GDir) listing = g_dir_open(dir, 0, NULL);
	const gchar *name;
	guint deeper = 0;

	while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
		g_autofree gchar *child_rel = (rel != NULL)
			? g_build_filename(rel, name, NULL) : g_strdup(name);
		g_autofree gchar *path = g_build_filename(root, child_rel, NULL);
		GStatBuf st;

		if (g_lstat(path, &st) != 0)
			continue;

		if (S_ISDIR(st.st_mode)) {
			if (g_strcmp0(name, ".git") == 0)
				continue;
			if (depth < MANIFEST_LEVELS)
				deeper += manifest_walk(manifest, root, child_rel, depth + 1);
			else
				deeper++;
		} else if (S_ISREG(st.st_mode)) {
			g_hash_table_insert(manifest, g_steal_pointer(&child_rel),
			                    g_strdup_printf("%" G_GINT64_FORMAT ":%"
			                                    G_GINT64_FORMAT,
			                                    (gint64)st.st_size,
			                                    (gint64)st.st_mtime));
		}
	}

	return deeper;
}

/*
 * One entry of the live workspace, @source, into the directory @into.
 *
 * A file is opened here and cp is given the descriptor: cp refuses a file
 * that is replaced between its look and its open ("as it was replaced
 * while being copied"), and a render replaces USER.org and the others by
 * renaming a new one over them (VENTURE #1139).  What is open stays the
 * whole file it was.  Everything else -- a link, a directory, a FIFO, a
 * file that cannot be opened -- is cp's to copy by name, or to refuse.
 */
static gboolean
clone_entry(const gchar *source, const gchar *into, GError **error)
{
	g_autoptr(GSubprocessLauncher) launcher =
		g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	g_autoptr(GSubprocess) cp = NULL;
	struct stat st;
	gint fd = open(source, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

	/* Gone since it was listed: there is nothing of it to clone. */
	if (fd < 0 && errno == ENOENT)
		return TRUE;

	if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
		g_autofree gchar *name = g_path_get_basename(source);
		g_autofree gchar *copy = g_build_filename(into, name, NULL);

		g_subprocess_launcher_take_fd(launcher, fd, 3);
		cp = g_subprocess_launcher_spawn(launcher, error, "cp",
		                                 "--preserve=all",
		                                 "--reflink=auto", "--",
		                                 "/proc/self/fd/3", copy, NULL);
	} else {
		if (fd >= 0)
			close(fd);
		cp = g_subprocess_launcher_spawn(launcher, error, "cp", "-a",
		                                 "--reflink=auto", "--", source,
		                                 into, NULL);
	}

	return cp != NULL && g_subprocess_wait_check(cp, NULL, error);
}

/*
 * The live workspace, cloned into @into: every entry but `tasks` (a task
 * checkout is made afresh by a delegation that names a repository) and
 * `.mcp.json` (rewritten for the copy, without the live agent's own
 * servers).  `cp --reflink=auto` shares blocks where the filesystem can
 * and copies where it cannot -- never a hard link, which would let an
 * edit in place in the copy change the live file.
 *
 * A listing read while a file is renamed over another may have neither of
 * the two, and the copy then had no USER.org and nothing said so.  So
 * @rendered, what a render writes, is looked up by name after it.
 */
static gboolean
clone_workspace(const gchar         *from,
                const gchar         *into,
                const gchar * const *rendered,
                GError             **error)
{
	g_autoptr(GDir) listing = NULL;
	const gchar *name;
	guint i;

	if (!clawt_ensure_dir(into, 0700, error))
		return FALSE;

	if (from == NULL || !g_file_test(from, G_FILE_TEST_IS_DIR))
		return TRUE;

	listing = g_dir_open(from, 0, error);
	if (listing == NULL)
		return FALSE;

	while ((name = g_dir_read_name(listing)) != NULL) {
		g_autofree gchar *source = NULL;

		if (g_strcmp0(name, "tasks") == 0 || g_strcmp0(name, ".mcp.json") == 0)
			continue;

		/*
		 * A write in flight: clawt_write_file_atomic()'s temporary,
		 * which the render worker may rename away while cp reads it
		 * (VENTURE #358).  Never part of the persona; the file it
		 * replaces is copied as it stands.
		 */
		if (strstr(name, ".tmp-") != NULL)
			continue;

		source = g_build_filename(from, name, NULL);
		if (!clone_entry(source, into, error)) {
			g_prefix_error(error, "cloning %s: ", source);
			return FALSE;
		}
	}

	for (i = 0; rendered[i] != NULL; i++) {
		g_autofree gchar *source = g_build_filename(from, rendered[i], NULL);
		g_autofree gchar *copy = g_build_filename(into, rendered[i], NULL);
		GStatBuf st;

		if (strchr(rendered[i], G_DIR_SEPARATOR) != NULL ||
		    g_lstat(copy, &st) == 0)
			continue;
		if (!clone_entry(source, into, error)) {
			g_prefix_error(error, "cloning %s: ", source);
			return FALSE;
		}
	}

	return TRUE;
}

/*
 * The live agent's memories, copied with SQLite's own VACUUM INTO: a
 * consistent snapshot of a database that may be open and being written,
 * read through a read-only connection, written to the copy's own file.
 * The live file is read once, here, and never opened by the copy.
 */
static void
copy_memories(GPtrArray *notes, const gchar *live_state,
              const gchar *copy_state)
{
	g_autofree gchar *live_store = clawt_agent_store_dir_beside(live_state);
	g_autofree gchar *copy_store = clawt_agent_store_dir_beside(copy_state);
	g_autofree gchar *from = g_build_filename(live_store, "memory.db", NULL);
	g_autofree gchar *into = g_build_filename(copy_store, "memory.db", NULL);
	g_autoptr(GError) store_error = NULL;
	g_autofree gchar *uri = NULL;
	gchar *sql;                 /* sqlite3_mprintf()'s: sqlite3_free() */
	sqlite3 *db = NULL;
	gchar *message = NULL;

	if (!g_file_test(from, G_FILE_TEST_IS_REGULAR))
		return;

	if (!clawt_agent_store_ready(into, &store_error)) {
		g_ptr_array_add(notes, g_strdup_printf(
			"its memories were not copied: %s", store_error->message));
		return;
	}

	uri = g_strdup_printf("file:%s?mode=ro", from);
	if (sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI,
	                    NULL) != SQLITE_OK) {
		g_ptr_array_add(notes, g_strdup_printf(
			"%s's memories could not be read (%s); its copy starts "
			"without them", live_state, db != NULL ? sqlite3_errmsg(db)
			                                       : "no database"));
		sqlite3_close(db);
		return;
	}

	sql = sqlite3_mprintf("VACUUM INTO %Q", into);
	if (sqlite3_exec(db, sql, NULL, NULL, &message) != SQLITE_OK) {
		g_ptr_array_add(notes, g_strdup_printf(
			"memories were not copied: %s", message != NULL ? message : "?"));
		sqlite3_free(message);
	}

	sqlite3_free(sql);
	sqlite3_close(db);
}

/*
 * The hosts a copy may reach: its model provider's, and nothing else.
 * Claude Code is the only CLI a rehearsal runs (its own tools are the
 * only ones the hook sees), and it talks to api.anthropic.com -- or to
 * a base URL the agent's environment moves it to, whose host is added.
 */
static GStrv
provider_hosts(ClawtAgentConfig *config)
{
	g_autoptr(GStrvBuilder) hosts = g_strv_builder_new();
	const gchar *base = clawt_agent_config_get_string(config,
	                                                  "env.ANTHROPIC_BASE_URL");

	g_strv_builder_add(hosts, "api.anthropic.com");

	if (base != NULL) {
		g_autoptr(GUri) uri = g_uri_parse(base, G_URI_FLAGS_NONE, NULL);

		if (uri != NULL && g_uri_get_host(uri) != NULL)
			g_strv_builder_add(hosts, g_uri_get_host(uri));
	}

	return g_strv_builder_end(hosts);
}

/* ── A copy's own CLI login (security review of #148) ─────────────── */

/* The most a copy's login may take on disk, all files together. */
#define REHEARSAL_LOGIN_MAX (64 * 1024 * 1024)

/* How deep a login is copied: a symlink loop ends here. */
#define REHEARSAL_LOGIN_DEPTH (12)

/*
 * What a login directory holds that is the CLI's history, not its
 * login: the session transcripts of every live agent, their todos,
 * shell snapshots and caches.  Left out of a copy's login, which starts
 * with none -- and `local`, where a CLI may be installed, which is the
 * program and is bound into the box as one (read-only) on its own.
 */
static const gchar *const LOGIN_LEFT_OUT[] = {
	"projects", "file-history", "debug", "shell-snapshots", "todos",
	"statsig", "telemetry", "paste-cache", "session-env", "sessions",
	"history.jsonl", "cache", "backups", "plans", "state",
	"stats-cache.json", "ide", "local", "logs",
	NULL
};

/*
 * @from copied to @to, 0600 files in 0700 directories, symlinks
 * followed.  Returns FALSE only when nothing could be made at all.
 */
static gboolean
login_copy(const gchar *from, const gchar *to, guint depth, gsize *budget,
           gboolean *clipped)
{
	if (depth > REHEARSAL_LOGIN_DEPTH)
		return FALSE;

	if (g_file_test(from, G_FILE_TEST_IS_DIR)) {
		g_autoptr(GDir) dir = g_dir_open(from, 0, NULL);
		const gchar *name;

		if (dir == NULL || g_mkdir_with_parents(to, 0700) != 0)
			return FALSE;

		while ((name = g_dir_read_name(dir)) != NULL) {
			g_autofree gchar *a = NULL;
			g_autofree gchar *b = NULL;

			if (depth == 0 && g_strv_contains(LOGIN_LEFT_OUT, name))
				continue;

			a = g_build_filename(from, name, NULL);
			b = g_build_filename(to, name, NULL);
			login_copy(a, b, depth + 1, budget, clipped);
		}

		return TRUE;
	}

	if (g_file_test(from, G_FILE_TEST_IS_REGULAR)) {
		g_autofree gchar *text = NULL;
		g_autofree gchar *base = g_path_get_basename(from);
		gsize length = 0;

		if (!g_file_get_contents(from, &text, &length, NULL))
			return FALSE;

		if (length > *budget) {
			*clipped = TRUE;
			return FALSE;
		}
		*budget -= length;

		if (g_strcmp0(base, ".claude.json") == 0) {
			g_autofree gchar *clean =
				clawt_login_claude_state_without_servers(text, length,
				                                         NULL);

			return g_file_set_contents_full(to, clean, -1,
			                                G_FILE_SET_CONTENTS_CONSISTENT,
			                                0600, NULL);
		}

		return g_file_set_contents_full(to, text, (gssize)length,
		                                G_FILE_SET_CONTENTS_CONSISTENT, 0600,
		                                NULL);
	}

	/* A socket, a device, a dangling link: not a login's. */
	return FALSE;
}

/*
 * The copy's own CLI login, seeded from the live one, for its box to bind
 * where the CLI looks (clawt_login_private_path()).  Not in its state
 * directory: from there the copy could swap the directory for a link to
 * the live login before its next start (VENTURE #973).  The credential
 * comes with it, so the copy can sign in; what the copy writes there -- a
 * refreshed token, a hook, a server -- stays there and goes with it.
 */
static void
copy_login(GPtrArray *notes, Copy *copy)
{
	gsize budget = REHEARSAL_LOGIN_MAX;
	gboolean clipped = FALSE;
	guint i;

	for (i = 0; copy->logins != NULL && copy->logins[i] != NULL; i++) {
		g_autofree gchar *base = g_path_get_basename(copy->logins[i]);
		g_autofree gchar *name = g_strdup_printf("%u-%s", i, base);
		g_autofree gchar *mine = g_build_filename(copy->login_root, name,
		                                          NULL);
		g_autofree gchar *parent = g_path_get_dirname(mine);

		if (!g_file_test(copy->logins[i], G_FILE_TEST_EXISTS))
			continue;

		if (g_mkdir_with_parents(parent, 0700) != 0 ||
		    !login_copy(copy->logins[i], mine, 0, &budget, &clipped))
			g_ptr_array_add(notes, g_strdup_printf(
				"%s's login %s could not be copied for its copy, which "
				"starts without it", copy->live, copy->logins[i]));
	}

	if (clipped)
		g_ptr_array_add(notes, g_strdup_printf(
			"%s's login is larger than a copy's may be; its copy has the "
			"files that fit", copy->live));
}

static void copy_remove(ClawtDaemon *self, Rehearsal *r, Copy *copy);

/*
 * A copy of @live in @r, cloned, configured and started.  Refused, with
 * the reason, for anything clawt_daemon_rehearsal_can_copy() refuses.
 */
/* A copy's start: one that did not happen takes the copy with it. */
static void
on_copy_started(ClawtDaemon  *self,
                const gchar  *agent_id,
                const GError *error,
                gpointer      data)
{
	Rehearsal *r;
	Copy *copy;

	if (error == NULL)
		return;

	r = find(self, data);
	copy = (r != NULL) ? copy_named(r, agent_id) : NULL;

	/*
	 * The copy can be removed before this start finishes.  The start
	 * is then refused, which is the removal winning, not a start that
	 * failed on its own (VENTURE #465).  The error reached this
	 * caller.  A copy that is still in the rehearsal warns below.
	 */
	if (copy == NULL ||
	    clawt_daemon_render_is_purging(self, agent_id)) {
		g_info("rehearsal %s: copy %s was not started: %s",
		       (const gchar *)data,
		       agent_id != NULL ? agent_id : "?",
		       error->message != NULL ? error->message : "not started");
		return;
	}

	g_warning("rehearsal %s: the copy %s did not start: %s",
	          (const gchar *)data, agent_id, error->message);
	copy_remove(self, r, copy);
}

/*
 * Making a copy, in three parts (VENTURE #416).
 *
 * copy_begin() decides, on the daemon's context, from what is in
 * memory: whether @live may be copied, the copy's id, its paths and the
 * live logins it is given a copy of.  copy_clone_run() does the disk
 * work -- the workspace cloned with cp, its memories with VACUUM INTO,
 * its login copied file by file -- and touches nothing of the daemon's,
 * so it runs on a pool thread.  copy_finish() puts the copy in the fleet,
 * back on the daemon's context.  copy_make() runs the three in a row for
 * a caller that cannot wait; copy_make_async() runs the middle one on a
 * thread, which is what routing, rehearsal.start and clawtilla_rehearse
 * use: a clone of a large workspace is seconds of cp, and on the
 * daemon's context it held every agent, timer and client behind it.
 */
typedef struct {
	gchar     *rid;
	Copy      *copy;        /* owned until copy_finish() hands it over */
	gchar     *live_state;
	gchar     *copy_state;
	GStrv      rendered;    /* the files a render writes in a workspace */
	GPtrArray *notes;       /* gathered by the clone, said in the report */
	GError    *error;       /* the clone's own failure */
	GSList    *waiters;     /* CopyWaiter: told when the copy is made */
} CopyMaking;

typedef void (*CopyMadeFunc)(ClawtDaemon  *self,
                             const gchar  *rid,
                             Copy         *copy,
                             const GError *error,
                             gpointer      data);

typedef struct {
	CopyMadeFunc   func;
	gpointer       data;
	GDestroyNotify destroy;
} CopyWaiter;

static guint copy_clone_delay_ms;

void
clawt_daemon_rehearsal_set_clone_delay(guint milliseconds)
{
	g_atomic_int_set(&copy_clone_delay_ms, milliseconds);
}

static void
copy_making_free(CopyMaking *making)
{
	g_free(making->rid);
	if (making->copy != NULL)
		copy_free(making->copy);
	g_free(making->live_state);
	g_free(making->copy_state);
	g_strfreev(making->rendered);
	g_ptr_array_unref(making->notes);
	g_clear_error(&making->error);
	g_slist_free_full(making->waiters, g_free);
	g_free(making);
}

/* The files a render may write in @agent's workspace; `.mcp.json` is not cloned. */
static GStrv
rendered_files(ClawtAgentConfig *agent)
{
	GPtrArray *names = g_ptr_array_new();
	g_autofree GStrv identity = clawt_workspace_effective_identity_files(agent);
	guint n_files = 0;
	const ClawtWorkspaceFile *files = clawt_workspace_files(&n_files);
	guint i;

	for (i = 0; identity[i] != NULL; i++)
		g_ptr_array_add(names, identity[i]);
	for (i = 0; i < n_files; i++)
		if (g_strcmp0(files[i].name, ".mcp.json") != 0)
			g_ptr_array_add(names, g_strdup(files[i].name));
	g_ptr_array_add(names, NULL);

	return (GStrv)g_ptr_array_free(names, FALSE);
}

static CopyMaking *
copy_begin(ClawtDaemon  *self,
           Rehearsal    *r,
           const gchar  *live,
           GError      **error)
{
	ClawtAgentConfig *live_config;
	g_autofree gchar *computer = NULL;
	CopyMaking *making;
	Copy *copy;

	if (!clawt_daemon_rehearsal_can_copy(self, live, &computer, error))
		return NULL;

	live_config = clawt_config_get_agent(self->config, live);

	copy = g_new0(Copy, 1);
	copy->live = g_strdup(live);
	copy->copy = copy_id_for(r->id, live);
	copy->computer = g_steal_pointer(&computer);
	copy->workspace = g_build_filename(r->dir, live, NULL);
	copy->live_workspace = clawt_agent_config_get_workspace(live_config);
	copy->manifest = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                       g_free);
	/* its own login, never the live one (security review of #148) */
	copy->logins = clawt_agent_confine_login_paths(live_config);
	copy->login_root = clawt_login_private_root(self->config, copy->copy);

	making = g_new0(CopyMaking, 1);
	making->rid = g_strdup(r->id);
	making->copy = copy;
	making->live_state = clawt_config_agent_state_dir(self->config, live);
	making->copy_state = clawt_config_agent_state_dir(self->config,
	                                                  copy->copy);
	making->rendered = rendered_files(live_config);
	making->notes = g_ptr_array_new_with_free_func(g_free);

	return making;
}

/* The disk work, on whichever thread: nothing of the daemon's touched. */
static void
copy_clone_run(CopyMaking *making)
{
	Copy *copy = making->copy;
	guint delay = (guint)g_atomic_int_get(&copy_clone_delay_ms);

	/* the test hook's slow disk */
	if (delay > 0)
		g_usleep((gulong)delay * 1000);

	if (!clone_workspace(copy->live_workspace, copy->workspace,
	                     (const gchar * const *)making->rendered,
	                     &making->error))
		return;
	manifest_walk(copy->manifest, copy->workspace, NULL, 0);

	/* Its memories, into its own state directory, and its own login. */
	if (making->copy_state != NULL &&
	    clawt_ensure_dir(making->copy_state, 0700, NULL)) {
		if (making->live_state != NULL)
			copy_memories(making->notes, making->live_state,
			              making->copy_state);
		copy_login(making->notes, copy);
	}
}

/*
 * What a clone left on disk, for a copy that is not going into the
 * fleet after all.  On the store writer: never the daemon's context.
 */
static void
copy_clone_discard(ClawtDaemon *self, CopyMaking *making)
{
	g_autofree gchar *parent = g_path_get_dirname(making->copy->workspace);
	g_autofree gchar *agents_root = g_build_filename(self->state_dir,
	                                                 "agents", NULL);

	clawt_store_writer_remove_tree(making->copy->workspace, parent,
	                               "a rehearsal copy's clone");
	{
		g_autofree gchar *stores = clawt_agent_store_root(self->state_dir);
		g_autofree gchar *store = clawt_agent_store_dir(self->state_dir,
		                                                making->copy->copy);

		clawt_store_writer_remove_tree(store, stores,
		                               "a rehearsal copy's store");
	}
	if (making->copy_state != NULL)
		clawt_store_writer_remove_tree(making->copy_state, agents_root,
		                               "a rehearsal copy's state");
}

/*
 * Puts a cloned copy in the fleet: configured, loaded, its network
 * narrowed and started.  Takes the copy out of @making.
 */
static Copy *
copy_finish(ClawtDaemon  *self,
            Rehearsal    *r,
            CopyMaking   *making,
            GError      **error)
{
	ClawtAgentConfig *copy_config;
	g_auto(GStrv) hosts = NULL;
	Copy *copy;
	guint i;

	if (making->error != NULL) {
		if (error != NULL)
			*error = g_error_copy(making->error);
		copy_clone_discard(self, making);
		return NULL;
	}

	copy = making->copy;

	if (clawt_config_add_rehearsal_agent(self->config, copy->copy, copy->live,
	                                     r->id, copy->workspace,
	                                     copy->computer, error) == NULL) {
		copy_clone_discard(self, making);
		return NULL;
	}

	making->copy = NULL;
	g_ptr_array_add(r->copies, copy);

	for (i = 0; i < making->notes->len; i++)
		g_ptr_array_add(r->notes,
		                g_strdup(g_ptr_array_index(making->notes, i)));

	if (g_strcmp0(copy->computer, "container") == 0)
		g_ptr_array_add(r->notes, g_strdup_printf(
			"%s works in a container: its copy has a fresh one from the same "
			"image, made only on first use, with none of the live "
			"container's state -- and clawtilla_computer_exec there is "
			"contained, because the container cannot be taken off the "
			"network in this version", copy->live));

	clawt_agent_manager_load(self->agents, NULL);
	clawt_event_bus_emit(self->bus, "agent.created", copy->copy);

	copy_config = clawt_config_get_agent(self->config, copy->copy);

	/*
	 * Its network, narrowed before it can open a connection: the gate
	 * refuses every host but its provider's, whatever egress.allow says.
	 */
	if (!clawt_daemon_egress_ensure(self, error)) {
		copy_remove(self, r, copy);
		return NULL;
	}
	hosts = provider_hosts(copy_config);
	clawt_egress_gate_set_only_hosts(self->egress_gate, copy->copy,
	                                 (const gchar * const *)hosts);

	/* Tests register the copy and drive it themselves. */
	if (self->rehearsal_no_start)
		return copy;

	/*
	 * Started, confined: the start itself refuses an agent that asks
	 * for bwrap where there is none, and never runs it without.
	 */
	if (!clawt_agent_confine_check(copy_config, error)) {
		copy_remove(self, r, copy);
		return NULL;
	}

	/*
	 * Without holding the loop (VENTURE #358): the copy's files go to
	 * the render worker and its computer comes up on a thread.  A start
	 * that fails takes the copy away then, and says why.
	 */
	clawt_daemon_start_agent_then(self, copy->copy, on_copy_started,
	                              g_strdup(r->id), g_free);

	return copy;
}

/*
 * A copy of @live in @r, cloned, configured and started, on the calling
 * thread: for a caller that cannot be answered later.  Refused, with the
 * reason, for anything clawt_daemon_rehearsal_can_copy() refuses.
 */
static Copy *
copy_make(ClawtDaemon  *self,
          Rehearsal    *r,
          const gchar  *live,
          GError      **error)
{
	CopyMaking *making;
	Copy *copy;

	/* one already on its way on a thread would be made twice */
	if (g_hash_table_contains(r->making, live)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s's copy is still being made; try again in a moment",
		            live);
		return NULL;
	}

	making = copy_begin(self, r, live, error);
	if (making == NULL)
		return NULL;

	copy_clone_run(making);
	copy = copy_finish(self, r, making, error);
	copy_making_free(making);

	return copy;
}

/* Back on the daemon's context: the clone is done, or failed. */
static void
on_copy_cloned(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ClawtDaemon *self = CLAWT_DAEMON(user_data);
	CopyMaking *making = g_task_get_task_data(G_TASK(result));
	g_autoptr(GError) error = NULL;
	Rehearsal *r = find(self, making->rid);
	g_autofree gchar *live = g_strdup(making->copy->live);
	Copy *copy = NULL;
	GSList *waiters;
	GSList *l;

	(void)source;

	if (r != NULL)
		g_hash_table_remove(r->making, live);

	/* The rehearsal ended while the clone ran: nothing goes in. */
	if (r == NULL || !rehearsal_is_running(r)) {
		g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "the rehearsal ended while %s's copy was made",
		            making->copy->live);
		copy_clone_discard(self, making);
	} else {
		copy = copy_finish(self, r, making, &error);

		/* for a synchronous resolve that asks again, not to clone again */
		if (copy == NULL && error != NULL)
			g_hash_table_replace(r->refused, g_strdup(live),
			                     g_strdup(error->message));
	}

	waiters = g_steal_pointer(&making->waiters);
	for (l = waiters; l != NULL; l = l->next) {
		CopyWaiter *waiter = l->data;

		waiter->func(self, making->rid, copy, error, waiter->data);
		if (waiter->destroy != NULL)
			waiter->destroy(waiter->data);
	}
	g_slist_free_full(waiters, g_free);

	g_object_unref(self);
}

static void
copy_clone_thread(GTask *task, gpointer source, gpointer data,
                  GCancellable *cancellable)
{
	(void)source;
	(void)cancellable;

	copy_clone_run(data);
	g_task_return_boolean(task, TRUE);
}

/*
 * A copy of @live in @r, cloned on a pool thread; @func is told on the
 * daemon's context, with the copy or the reason there is none.  A second
 * ask for the same agent while the first is cloning waits for it rather
 * than cloning again.  @func may be called before this returns, for a
 * refusal decided from memory.
 */
static void
copy_make_async(ClawtDaemon    *self,
                Rehearsal      *r,
                const gchar    *live,
                CopyMadeFunc    func,
                gpointer        data,
                GDestroyNotify  destroy)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GTask) task = NULL;
	CopyWaiter *waiter = g_new0(CopyWaiter, 1);
	CopyMaking *making;
	Copy *done;

	waiter->func = func;
	waiter->data = data;
	waiter->destroy = destroy;

	making = g_hash_table_lookup(r->making, live);
	if (making != NULL) {
		making->waiters = g_slist_append(making->waiters, waiter);
		return;
	}

	done = copy_of_live(r, live);
	if (done == NULL) {
		making = copy_begin(self, r, live, &error);
		if (making == NULL) {
			func(self, r->id, NULL, error, data);
			if (destroy != NULL)
				destroy(data);
			g_free(waiter);
			return;
		}
	} else {
		func(self, r->id, done, NULL, data);
		if (destroy != NULL)
			destroy(data);
		g_free(waiter);
		return;
	}

	g_hash_table_remove(r->refused, live);
	making->waiters = g_slist_append(making->waiters, waiter);
	g_hash_table_insert(r->making, g_strdup(live), making);

	if (self->main_context != NULL)
		g_main_context_push_thread_default(self->main_context);
	task = g_task_new(NULL, NULL, on_copy_cloned, g_object_ref(self));
	if (self->main_context != NULL)
		g_main_context_pop_thread_default(self->main_context);

	/* r->making only names it: the task owns it, past the rehearsal */
	g_task_set_task_data(task, making, (GDestroyNotify)copy_making_free);
	g_task_run_in_thread(task, copy_clone_thread);
}

/* A copy and everything it left, gone: stopped, unsaved, removed. */
static void
copy_remove(ClawtDaemon *self, Rehearsal *r, Copy *copy)
{
	g_autofree gchar *agents_root = g_build_filename(self->state_dir, "agents",
	                                                 NULL);
	g_autofree gchar *state = g_build_filename(agents_root, copy->copy, NULL);

	/*
	 * Skip renders before the stop.  The trees go after load() queues
	 * the mailbox close, in one job, so neither writer recreates them
	 * (VENTURE #465).  Called on the loop: it does not wait.
	 */
	clawt_daemon_render_skip_agent(self, copy->copy);

	if (self->agents != NULL &&
	    clawt_agent_manager_get(self->agents, copy->copy) != NULL)
		clawt_daemon_stop_agent_for_good(self, copy->copy, FALSE,
		                                 "the rehearsal's copy was removed");

	if (self->egress_gate != NULL) {
		clawt_egress_gate_set_only_hosts(self->egress_gate, copy->copy, NULL);
		clawt_egress_gate_close(self->egress_gate, copy->copy);
	}

	if (self->config != NULL &&
	    clawt_config_remove_scratch_agent(self->config, copy->copy)) {
		/* agent.removed: on_agent_removed_announce() */
		clawt_agent_manager_load(self->agents, NULL);
	} else if (self->agents != NULL &&
	           clawt_agent_manager_get(self->agents, copy->copy) != NULL &&
	           (self->config == NULL ||
	            clawt_config_get_agent(self->config, copy->copy) == NULL)) {
		clawt_agent_manager_load(self->agents, NULL);
	}

	{
		g_autofree gchar *what_workspace = g_strdup_printf(
			"rehearsal %s: %s's workspace", r->id, copy->copy);
		g_autofree gchar *what_state = g_strdup_printf(
			"rehearsal %s: %s's state", r->id, copy->copy);

		clawt_daemon_purge_two_dirs(self, copy->copy, copy->workspace, r->dir,
		                            what_workspace, state, agents_root,
		                            what_state);
	}

	g_ptr_array_remove(r->copies, copy);
}

/* ── Routing: delegation reaches copies ───────────────────────────── */

static gboolean
may_copy(Rehearsal *r, const gchar *live, gchar **why)
{
	if (r->allowed != NULL &&
	    !g_strv_contains((const gchar * const *)r->allowed, live)) {
		*why = g_strdup("it is not among the agents this rehearsal may copy");
		return FALSE;
	}

	if ((gint64)(r->copies->len + g_hash_table_size(r->making)) >=
	    r->max_agents) {
		*why = g_strdup_printf("the rehearsal already has its %"
		                       G_GINT64_FORMAT " copies (rehearsal.max_agents)",
		                       r->max_agents);
		return FALSE;
	}

	return TRUE;
}

static gchar *
hook_resolve(const gchar  *agent_id,
             const gchar  *target,
             gchar       **why,
             gpointer      user_data)
{
	ClawtDaemon *self = user_data;
	Rehearsal *r = rehearsal_of_agent(self, agent_id);
	g_autoptr(GError) error = NULL;
	const gchar *theirs;
	Copy *copy;

	*why = NULL;

	if (r == NULL || target == NULL || !rehearsal_is_running(r)) {
		*why = g_strdup("the rehearsal is over");
		return NULL;
	}

	/* One of its own copies, named by its copy id: itself. */
	theirs = clawt_daemon_rehearsal_of(self, target);
	if (theirs != NULL) {
		if (g_strcmp0(theirs, r->id) == 0)
			return g_strdup(target);

		*why = g_strdup("it is another rehearsal's copy");
		return NULL;
	}

	copy = copy_of_live(r, target);
	if (copy != NULL)
		return g_strdup(copy->copy);

	if (clawt_config_get_agent(self->config, target) == NULL) {
		*why = g_strdup("there is no agent of that name here");
		return NULL;
	}

	/*
	 * Cloned on a thread for this call (VENTURE #416, hook_make_copies())
	 * and refused there: said, and not cloned again here.
	 */
	{
		const gchar *refused = g_hash_table_lookup(r->refused, target);

		if (refused != NULL) {
			*why = g_strdup(refused);
			g_ptr_array_add(r->notes, g_strdup_printf(
				"%s was named and not copied: %s", target, refused));
			return NULL;
		}
	}

	if (!may_copy(r, target, why))
		return NULL;

	/*
	 * Made lazily, on the first delegation that names it -- here only
	 * for a route that cannot wait; the deferred one has made it already.
	 */
	copy = copy_make(self, r, target, &error);
	if (copy == NULL) {
		*why = g_strdup(error->message);
		g_ptr_array_add(r->notes, g_strdup_printf(
			"%s was named and not copied: %s", target, error->message));
		return NULL;
	}

	rehearsal_save_later(r);
	return g_strdup(copy->copy);
}

/*
 * Whether naming @target from @agent_id would make a copy: a live agent
 * of the fleet, not yet copied in that rehearsal and allowed to be.  The
 * tools then take the deferred route, and hook_make_copies() clones it
 * on a thread before the call is judged (VENTURE #416).
 */
static gboolean
hook_wants_copy(const gchar *agent_id,
                const gchar *target,
                gpointer     user_data)
{
	ClawtDaemon *self = user_data;
	Rehearsal *r = rehearsal_of_agent(self, agent_id);
	g_autofree gchar *why = NULL;

	if (r == NULL || target == NULL || !rehearsal_is_running(r) ||
	    clawt_daemon_rehearsal_of(self, target) != NULL ||
	    copy_of_live(r, target) != NULL ||
	    clawt_config_get_agent(self->config, target) == NULL)
		return FALSE;

	if (g_hash_table_contains(r->making, target))
		return TRUE;

	return may_copy(r, target, &why);
}

typedef struct {
	guint                    waiting;
	ClawtMcpRehearsalReady   done;
	gpointer                 data;
} CopiesWait;

static void
on_one_copy_made(ClawtDaemon  *self,
                 const gchar  *rid,
                 Copy         *copy,
                 const GError *error,
                 gpointer      data)
{
	CopiesWait *wait = data;
	Rehearsal *r = find(self, rid);

	/* told in the words the resolve that follows will use */
	(void)error;

	if (copy != NULL && r != NULL)
		rehearsal_save_later(r);

	if (--wait->waiting > 0)
		return;

	wait->done(wait->data);
	g_free(wait);
}

/*
 * The copies @targets would need, cloned on a thread; @done once every
 * one is made or refused.  What became of each is what the resolve that
 * follows finds: the copy, or the refusal in r->refused.
 */
static void
hook_make_copies(const gchar             *agent_id,
                 const gchar * const     *targets,
                 ClawtMcpRehearsalReady   done,
                 gpointer                 done_data,
                 gpointer                 user_data)
{
	ClawtDaemon *self = user_data;
	Rehearsal *r = rehearsal_of_agent(self, agent_id);
	CopiesWait *wait = g_new0(CopiesWait, 1);
	guint i;

	wait->done = done;
	wait->data = done_data;
	wait->waiting = 1;   /* held across the loop: a refusal answers at once */

	for (i = 0; r != NULL && targets != NULL && targets[i] != NULL; i++) {
		if (!hook_wants_copy(agent_id, targets[i], self))
			continue;
		wait->waiting++;
		copy_make_async(self, r, targets[i], on_one_copy_made, wait, NULL);
	}

	if (--wait->waiting > 0)
		return;

	done(done_data);
	g_free(wait);
}

static const gchar *
hook_of_agent(const gchar *agent_id, gpointer user_data)
{
	return clawt_daemon_rehearsal_of(user_data, agent_id);
}

static void
hook_record(const gchar               *agent_id,
            const gchar               *room,
            const gchar               *tool,
            ClawtRehearsalDisposition  disposition,
            const gchar               *label,
            JsonObject                *arguments,
            gpointer                   user_data)
{
	clawt_daemon_rehearsal_note_call(user_data, agent_id, room, tool,
	                                 disposition, label, arguments);
}

/* ── Finishing ────────────────────────────────────────────────────── */

/* ── Secrets kept out of the report (security review of #148) ─────── */

/* Every string of 16 bytes or more in @node: a token's shape. */
static void
secrets_walk(JsonNode *node, GPtrArray *out)
{
	if (node == NULL)
		return;

	if (JSON_NODE_HOLDS_OBJECT(node)) {
		JsonObject *object = json_node_get_object(node);
		g_autoptr(GList) members = json_object_get_members(object);
		GList *l;

		for (l = members; l != NULL; l = l->next)
			secrets_walk(json_object_get_member(object, l->data), out);
	} else if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *array = json_node_get_array(node);
		guint i;

		for (i = 0; i < json_array_get_length(array); i++)
			secrets_walk(json_array_get_element(array, i), out);
	} else if (JSON_NODE_HOLDS_VALUE(node) &&
	           json_node_get_value_type(node) == G_TYPE_STRING &&
	           strlen(json_node_get_string(node)) >= 16) {
		g_ptr_array_add(out, g_strdup(json_node_get_string(node)));
	}
}

/*
 * The live credentials a copy's box could read: every token in the
 * credential file of each login it was given a copy of.  Read when the
 * report is written, so a token refreshed since the clone is the one
 * looked for.
 */
static GPtrArray *
rehearsal_secrets(Rehearsal *r)
{
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	guint i;

	for (i = 0; i < r->copies->len; i++) {
		Copy *copy = g_ptr_array_index(r->copies, i);
		guint j;

		for (j = 0; copy->logins != NULL && copy->logins[j] != NULL; j++) {
			g_autofree gchar *base = g_path_get_basename(copy->logins[j]);
			g_autofree gchar *file = g_file_test(copy->logins[j],
			                                     G_FILE_TEST_IS_DIR)
				? g_build_filename(copy->logins[j], ".credentials.json",
				                   NULL)
				: (g_str_has_suffix(base, ".json") &&
				   strstr(base, "credentials") != NULL)
					? g_strdup(copy->logins[j]) : NULL;
			g_autoptr(JsonParser) parser = json_parser_new();

			if (file != NULL &&
			    json_parser_load_from_file(parser, file, NULL))
				secrets_walk(json_parser_get_root(parser), out);
		}
	}

	return out;
}

/*
 * @text with every one of @secrets taken out, and then whatever
 * clawt_redact_secrets() recognises by shape: a copy can read its
 * login's credential, and anything it writes into a file, a message or
 * a result would otherwise be in the report every client shows.
 */
static gchar *
redact(const gchar *text, GPtrArray *secrets)
{
	g_autofree gchar *work = g_strdup(text);
	guint i;

	if (text == NULL)
		return NULL;

	for (i = 0; secrets != NULL && i < secrets->len; i++) {
		const gchar *secret = g_ptr_array_index(secrets, i);

		if (strstr(work, secret) != NULL) {
			g_auto(GStrv) parts = g_strsplit(work, secret, -1);

			g_free(work);
			work = g_strjoinv("[REDACTED]", parts);
		}
	}

	return clawt_redact_secrets(work);
}

/* Each task a copy was given, with what it concluded, redacted. */
static JsonArray *
collect_conclusions(ClawtDaemon *self, Rehearsal *r, GPtrArray *secrets)
{
	JsonArray *out = json_array_new();
	guint i;

	for (i = 0; self->tasks != NULL && i < r->copies->len; i++) {
		Copy *copy = g_ptr_array_index(r->copies, i);
		g_autoptr(GPtrArray) tasks = clawt_task_manager_list(self->tasks,
		                                                     copy->copy, TRUE);
		guint j;

		for (j = 0; tasks != NULL && j < tasks->len; j++) {
			ClawtTask *task = g_ptr_array_index(tasks, j);
			JsonObject *one = json_object_new();

			json_object_set_string_member(one, "agent", copy->live);
			json_object_set_string_member(one, "copy", copy->copy);
			json_object_set_string_member(one, "task", clawt_task_get_id(task));
			if (clawt_task_get_parent_id(task) != NULL)
				json_object_set_string_member(one, "parent",
				                              clawt_task_get_parent_id(task));
			json_object_set_string_member(one, "state", clawt_enum_to_nick(
				CLAWT_TYPE_TASK_STATE, clawt_task_get_state(task)));
			if (clawt_task_get_prompt(task) != NULL) {
				g_autofree gchar *clean = redact(clawt_task_get_prompt(task),
				                                 secrets);

				json_object_set_string_member(one, "prompt", clean);
			}
			if (clawt_task_get_result(task) != NULL) {
				g_autofree gchar *clean = redact(clawt_task_get_result(task),
				                                 secrets);

				json_object_set_string_member(one, "result", clean);
			}
			json_array_add_object_element(out, one);
		}
	}

	return out;
}

/* The provenance ledger's steps for this rehearsal (VENTURE #149). */
static JsonArray *
collect_steps(ClawtDaemon *self, Rehearsal *r)
{
	JsonArray *out = json_array_new();
	g_autoptr(GPtrArray) rows = NULL;
	guint i;

	if (self->provenance == NULL)
		return out;

	rows = clawt_provenance_steps_for_rehearsal(self->provenance, r->id, NULL);

	for (i = 0; rows != NULL && i < rows->len; i++) {
		g_autoptr(JsonBuilder) builder = json_builder_new();

		/* the step adds itself as an object, where a value goes */
		clawt_provenance_step_to_json(g_ptr_array_index(rows, i), builder);
		json_array_add_element(out, json_builder_get_root(builder));
	}

	return out;
}

/*
 * One copy's workspace as the diff worker sees it: copies of the paths
 * and of its manifest, so nothing the loop owns is read off it.
 */
typedef struct {
	gchar      *live;
	gchar      *copy;
	gchar      *workspace;
	gchar      *live_workspace;
	GHashTable *manifest;
} DiffCopy;

static void
diff_copy_free(gpointer data)
{
	DiffCopy *copy = data;

	g_free(copy->live);
	g_free(copy->copy);
	g_free(copy->workspace);
	g_free(copy->live_workspace);
	g_clear_pointer(&copy->manifest, g_hash_table_unref);
	g_free(copy);
}

/*
 * @text cut to at most @budget bytes, at a character boundary: a cut in
 * the middle of a character left the report with half of one, which is
 * not UTF-8 (VENTURE #768).
 */
static void
clip_utf8(gchar *text, gsize budget)
{
	gchar *end;

	if (strlen(text) <= budget)
		return;

	end = text + budget;
	while (end > text && ((guchar)*end & 0xC0) == 0x80)
		end--;
	*end = '\0';
}

/*
 * `git diff --no-index` of @theirs against @mine, at most @cap bytes of
 * it: the rest is not read, and the diff is stopped.  It was read whole
 * with g_subprocess_communicate_utf8() and clipped afterwards, so a
 * multi-gigabyte file was read into memory to keep 256 KiB of it -- and
 * refused entirely when it was not UTF-8.  Worker only.
 */
static gchar *
bounded_diff(const gchar *theirs, const gchar *mine, gsize cap)
{
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) diff = NULL;
	g_autoptr(GString) out = g_string_new(NULL);
	GInputStream *stream;
	gchar chunk[8192];
	gboolean cut = FALSE;

	/* From the root, so that no repository around the daemon has a say. */
	launcher = clawt_git_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                  G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	g_subprocess_launcher_set_cwd(launcher, "/");
	diff = g_subprocess_launcher_spawn(launcher, NULL, "git", "diff",
	                                   "--no-index", "--no-ext-diff",
	                                   "--no-textconv", "--no-color", "--",
	                                   theirs, mine, NULL);
	if (diff == NULL)
		return NULL;

	stream = g_subprocess_get_stdout_pipe(diff);
	for (;;) {
		gssize got = g_input_stream_read(stream, chunk, sizeof chunk, NULL,
		                                 NULL);

		if (got <= 0)
			break;
		g_string_append_len(out, chunk, got);
		if (out->len >= cap) {
			g_string_truncate(out, cap);
			cut = TRUE;
			break;
		}
	}

	if (cut)
		g_subprocess_force_exit(diff);
	g_subprocess_wait(diff, NULL, NULL);

	return g_utf8_make_valid(out->str, (gssize)out->len);
}

/*
 * What changed in each copy's workspace: the files whose size or time
 * moved since the clone, new ones and removed ones, with a diff of each
 * against the live file (read-only, through git diff --no-index),
 * redacted before it is clipped to the budget.  On the rehearsal's
 * diff worker (VENTURE #768): up to 400 git processes a copy, each run
 * on the loop, held the daemon for as long as they took.  What the report
 * is to say about them goes into @notes.
 */
static JsonArray *
collect_diffs(GPtrArray *copies, GPtrArray *secrets, GPtrArray *notes)
{
	JsonArray *out = json_array_new();
	gsize budget = REHEARSAL_DIFF_MAX;
	gsize longest = 0;
	guint i;

	/* Read past the budget by the longest secret, so none is cut in two. */
	for (i = 0; secrets != NULL && i < secrets->len; i++)
		longest = MAX(longest, strlen(g_ptr_array_index(secrets, i)));

	for (i = 0; i < copies->len; i++) {
		DiffCopy *copy = g_ptr_array_index(copies, i);
		g_autoptr(GHashTable) now = g_hash_table_new_full(g_str_hash,
		                                                  g_str_equal,
		                                                  g_free, g_free);
		JsonObject *one = json_object_new();
		JsonArray *files = json_array_new();
		GHashTableIter iter;
		gpointer key;
		gpointer value;
		guint listed = 0;
		guint deeper = manifest_walk(now, copy->workspace, NULL, 0);

		if (deeper > 0)
			g_ptr_array_add(notes, g_strdup_printf(
				"%s has %u director%s nested more than %d levels deep in "
				"its workspace: what changed in there is not shown",
				copy->live, deeper, deeper == 1 ? "y" : "ies",
				MANIFEST_LEVELS));

		g_hash_table_iter_init(&iter, now);
		while (g_hash_table_iter_next(&iter, &key, &value) &&
		       listed < REHEARSAL_FILES_MAX) {
			const gchar *before = g_hash_table_lookup(copy->manifest, key);
			JsonObject *file;

			if (before != NULL && g_strcmp0(before, value) == 0)
				continue;

			file = json_object_new();
			json_object_set_string_member(file, "path", key);
			json_object_set_string_member(file, "change",
			                              before == NULL ? "added"
			                                             : "modified");

			if (budget > 0 && copy->live_workspace != NULL) {
				g_autofree gchar *mine = g_build_filename(copy->workspace,
				                                          key, NULL);
				g_autofree gchar *theirs = (before != NULL)
					? g_build_filename(copy->live_workspace, key, NULL)
					: g_strdup("/dev/null");
				g_autofree gchar *raw = bounded_diff(theirs, mine,
				                                     budget + longest);
				g_autofree gchar *text = NULL;

				if (raw != NULL) {
					text = redact(raw, secrets);
					clip_utf8(text, budget);
					budget -= strlen(text);
					json_object_set_string_member(file, "diff", text);
				}
			}

			json_array_add_object_element(files, file);
			listed++;
		}

		g_hash_table_iter_init(&iter, copy->manifest);
		while (g_hash_table_iter_next(&iter, &key, &value) &&
		       listed < REHEARSAL_FILES_MAX) {
			JsonObject *file;

			if (g_hash_table_contains(now, key))
				continue;

			file = json_object_new();
			json_object_set_string_member(file, "path", key);
			json_object_set_string_member(file, "change", "removed");
			json_array_add_object_element(files, file);
			listed++;
		}

		json_object_set_string_member(one, "agent", copy->live);
		json_object_set_string_member(one, "copy", copy->copy);
		json_object_set_array_member(one, "files", files);
		json_array_add_object_element(out, one);
	}

	return out;
}

/*
 * Whether @room is the rehearsal's own: nobody in it is a live agent.
 * Its copies, the rehearsal's sender, the operator -- a room of only
 * those exists because of the rehearsal and goes with it.  A room with
 * a live agent in it is the fleet's (security review of #148).
 */
static gboolean
room_is_rehearsals(ClawtDaemon *self, ClawtRoom *room)
{
	GPtrArray *members = clawt_room_get_members(room);
	guint i;

	for (i = 0; members != NULL && i < members->len; i++) {
		const gchar *member = g_ptr_array_index(members, i);

		if (clawt_config_get_agent(self->config, member) != NULL &&
		    clawt_daemon_rehearsal_of(self, member) == NULL)
			return FALSE;
	}

	return TRUE;
}

/*
 * A transcript per room a copy was in, into the rehearsal's directory,
 * redacted.  The rehearsal's own rooms are then taken out of the
 * fleet's list, their transcripts with them.  A live room a copy was in
 * anyway -- the operator can put one in any room -- keeps its history
 * and stays; only the copies leave it.
 */
static JsonArray *
collect_transcripts(ClawtDaemon *self, Rehearsal *r, GPtrArray *secrets)
{
	JsonArray *out = json_array_new();
	g_autoptr(GPtrArray) rooms = NULL;
	g_autoptr(GPtrArray) gone = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *into = g_build_filename(r->dir, "transcripts", NULL);
	g_autofree gchar *from_dir = g_build_filename(self->state_dir,
	                                              "transcripts", NULL);
	guint i;

	if (self->rooms == NULL || !clawt_ensure_dir(into, 0700, NULL))
		return out;

	rooms = clawt_room_manager_list(self->rooms);

	for (i = 0; rooms != NULL && i < rooms->len; i++) {
		ClawtRoom *room = g_ptr_array_index(rooms, i);
		const gchar *room_id = clawt_room_get_id(room);
		g_autofree gchar *name = NULL;
		g_autofree gchar *from = NULL;
		g_autofree gchar *to = NULL;
		g_autofree gchar *text = NULL;
		gboolean mine = FALSE;
		gboolean own;
		guint j;

		for (j = 0; j < r->copies->len && !mine; j++)
			mine = clawt_room_has_member(room,
				((Copy *)g_ptr_array_index(r->copies, j))->copy);

		if (!mine)
			continue;

		own = room_is_rehearsals(self, room);
		name = g_strdup_printf("%s.ndjson", room_id);
		g_strdelimit(name, "/\\", '_');
		from = g_build_filename(from_dir, name, NULL);
		to = g_build_filename(into, name, NULL);

		if (g_file_get_contents(from, &text, NULL, NULL)) {
			g_autofree gchar *clean = redact(text, secrets);

			g_file_set_contents_full(to, clean, -1,
			                         G_FILE_SET_CONTENTS_CONSISTENT, 0600,
			                         NULL);
			if (own)
				g_unlink(from);
		}

		json_array_add_string_element(out, name);

		if (own) {
			g_ptr_array_add(gone, g_strdup(room_id));
		} else {
			for (j = 0; j < r->copies->len; j++)
				clawt_room_remove_member(room,
					((Copy *)g_ptr_array_index(r->copies, j))->copy);
			g_ptr_array_add(r->notes, g_strdup_printf(
				"%s has live agents in it: its history stays with the "
				"fleet, and the report has a copy", room_id));
		}
	}

	for (i = 0; i < gone->len; i++)
		clawt_room_manager_remove(self->rooms, g_ptr_array_index(gone, i));

	return out;
}

typedef struct {
	ClawtDaemon *daemon;
	gchar       *id;
} Teardown;

/* The copies removed, once whatever settled the rehearsal has returned. */
static gboolean
teardown_idle(gpointer data)
{
	Teardown *teardown = data;
	Rehearsal *r = find(teardown->daemon, teardown->id);

	if (r != NULL) {
		g_hash_table_remove_all(r->pipes);
		while (r->copies->len > 0)
			copy_remove(teardown->daemon, r,
			            g_ptr_array_index(r->copies, 0));
	}

	g_object_unref(teardown->daemon);
	g_free(teardown->id);
	g_free(teardown);
	return G_SOURCE_REMOVE;
}

static void rehearsal_report(ClawtDaemon *self, Rehearsal *r,
                             JsonArray *diffs);

/*
 * Diff jobs whose report has not been written yet, counted on the
 * daemon itself (main context only), for the tests' drain.
 */
#define DIFFS_OUT "clawt-rehearsal-diffs-out"

static void
diffs_out_add(ClawtDaemon *self, gint by)
{
	gint now = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(self), DIFFS_OUT));

	g_object_set_data(G_OBJECT(self), DIFFS_OUT, GINT_TO_POINTER(now + by));
}

typedef struct {
	ClawtDaemon *daemon;    /* reffed */
	gchar       *id;
	GPtrArray   *copies;    /* DiffCopy */
	GPtrArray   *secrets;
	JsonArray   *diffs;     /* the worker's answer */
	GPtrArray   *notes;     /* and what to say beside it */
} DiffJob;

static void
diff_job_free(gpointer data)
{
	DiffJob *job = data;

	g_object_unref(job->daemon);
	g_free(job->id);
	g_ptr_array_unref(job->copies);
	g_ptr_array_unref(job->secrets);
	g_ptr_array_unref(job->notes);
	g_clear_pointer(&job->diffs, json_array_unref);
	g_free(job);
}

static void
diffs_note(Rehearsal *r, DiffJob *job)
{
	guint i;

	for (i = 0; i < job->notes->len; i++)
		g_ptr_array_add(r->notes,
		                g_strdup(g_ptr_array_index(job->notes, i)));
}

static void
diffs_thread(GTask *task, gpointer source, gpointer data,
             GCancellable *cancellable)
{
	DiffJob *job = data;

	(void)source;
	(void)cancellable;
	job->diffs = collect_diffs(job->copies, job->secrets,
	                           job->notes);
	g_task_return_boolean(task, TRUE);
}

static void
on_diffs(GObject *source, GAsyncResult *result, gpointer data)
{
	DiffJob *job = g_task_get_task_data(G_TASK(result));
	Rehearsal *r = find(job->daemon, job->id);

	(void)source;
	(void)data;

	/* Gone with the daemon's stop: nothing left to report to. */
	if (r != NULL) {
		diffs_note(r, job);
		rehearsal_report(job->daemon, r, g_steal_pointer(&job->diffs));
	}
	diffs_out_add(job->daemon, -1);
}

/*
 * Collects the copies' diffs on a worker, then writes the report --
 * or, when the daemon is stopping (@now), here and at once: the copies
 * are removed straight after, and the loop will not run again.
 */
static void
diffs_start(ClawtDaemon *self, Rehearsal *r, gboolean now)
{
	g_autoptr(GTask) task = NULL;
	DiffJob *job = g_new0(DiffJob, 1);
	guint i;

	job->daemon = g_object_ref(self);
	job->id = g_strdup(r->id);
	job->secrets = rehearsal_secrets(r);
	job->notes = g_ptr_array_new_with_free_func(g_free);
	job->copies = g_ptr_array_new_with_free_func(diff_copy_free);

	for (i = 0; i < r->copies->len; i++) {
		Copy *copy = g_ptr_array_index(r->copies, i);
		DiffCopy *one = g_new0(DiffCopy, 1);
		GHashTableIter iter;
		gpointer key;
		gpointer value;

		one->live = g_strdup(copy->live);
		one->copy = g_strdup(copy->copy);
		one->workspace = g_strdup(copy->workspace);
		one->live_workspace = g_strdup(copy->live_workspace);
		one->manifest = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                      g_free, g_free);
		g_hash_table_iter_init(&iter, copy->manifest);
		while (g_hash_table_iter_next(&iter, &key, &value))
			g_hash_table_insert(one->manifest, g_strdup(key),
			                    g_strdup(value));
		g_ptr_array_add(job->copies, one);
	}

	if (now) {
		JsonArray *diffs = collect_diffs(job->copies, job->secrets,
	                           job->notes);

		diffs_note(r, job);
		rehearsal_report(self, r, diffs);
		diff_job_free(job);
		return;
	}

	diffs_out_add(self, 1);
	g_main_context_push_thread_default(self->main_context);
	task = g_task_new(NULL, NULL, on_diffs, NULL);
	g_main_context_pop_thread_default(self->main_context);
	g_task_set_task_data(task, job, diff_job_free);
	g_task_run_in_thread(task, diffs_thread);
}

static gboolean
diffs_wait_bound(gpointer data)
{
	(void)data;
	return G_SOURCE_REMOVE;
}

/*
 * Runs the daemon's context until every diff job has reported, pushed
 * as the daemon runs it.  The tests' drain, and the stop: a job still on
 * its worker holds the daemon, and its completion needs the loop.
 */
static void
diffs_wait(ClawtDaemon *self)
{
	gint64 deadline = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;

	g_main_context_push_thread_default(self->main_context);
	while (GPOINTER_TO_INT(g_object_get_data(G_OBJECT(self), DIFFS_OUT)) > 0 &&
	       g_get_monotonic_time() < deadline) {
		/* bounded: each turn waits at most 50 ms for anything */
		GSource *bound = g_timeout_source_new(50);

		g_source_set_callback(bound, diffs_wait_bound, NULL, NULL);
		g_source_attach(bound, self->main_context);
		g_main_context_iteration(self->main_context, TRUE);
		g_source_destroy(bound);
		g_source_unref(bound);
	}
	g_main_context_pop_thread_default(self->main_context);
}

/* Test only.  See clawt-daemon-private.h. */
void
clawt_daemon_rehearsal_test_drain(ClawtDaemon *self)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	diffs_wait(self);
	while (g_main_context_iteration(self->main_context, FALSE))
		;
}

/*
 * The end of a rehearsal, however it came: its root task settled, it
 * was cancelled, or the watchdog stopped it.  Its work is stopped, its
 * report written with everything only an ending can read, and its copies
 * removed -- not here, inside whatever signal said so, but once that has
 * returned.  Called again, it does nothing.
 */
static void
rehearsal_finish_full(ClawtDaemon *self, Rehearsal *r, const gchar *state,
                      const gchar *reason, gboolean now)
{
	guint i;

	if (r->finishing)
		return;
	r->finishing = TRUE;

	g_free(r->state);
	r->state = g_strdup(state);
	g_free(r->reason);
	r->reason = g_strdup(reason);
	r->finished_at = g_get_real_time() / G_USEC_PER_SEC;

	/*
	 * The work stopped first, so nothing more is recorded under it --
	 * all of it, not only the root (security review of #148, round 3).
	 * The root can complete while a task one copy gave another is still
	 * open; cancelling only an unfinished root left that child to
	 * outlive the copies, and once they were gone nothing knew it for a
	 * rehearsal's: its later events went out unstamped, to plugins and
	 * the incident desk.  So the root is cancelled whatever its state
	 * (the manager cascades to everything below it, and leaves a
	 * finished root as it is), and then every open task a copy of this
	 * rehearsal gave or was given, whether or not it hangs from the
	 * root.  A stalled root is the exception: the manager would cancel
	 * it, and the record would lose that the work stalled (VENTURE
	 * #921), so what it handed on is cancelled instead.  Ids first: a
	 * cancel emits, and a handler may change the set being walked.  Done
	 * while the copies still exist, so every cancellation is stamped as
	 * the rehearsal's.
	 */
	if (self->tasks != NULL) {
		const gchar *why = reason != NULL ? reason : "the rehearsal ended";
		g_autoptr(GPtrArray) open = g_ptr_array_new_with_free_func(g_free);
		g_autoptr(GPtrArray) all = NULL;
		ClawtTask *root = r->root_task != NULL
			? clawt_task_manager_get(self->tasks, r->root_task) : NULL;

		if (root != NULL && clawt_task_get_state(root) == CLAWT_TASK_STALLED) {
			g_autoptr(GPtrArray) kids = clawt_task_manager_list_children(
				self->tasks, r->root_task);

			for (i = 0; i < kids->len; i++)
				g_ptr_array_add(open, g_strdup(clawt_task_get_id(
					g_ptr_array_index(kids, i))));
		} else if (r->root_task != NULL) {
			clawt_task_manager_cancel(self->tasks, r->root_task, why,
			                          REHEARSAL_SENDER);
		}

		all = clawt_task_manager_list(self->tasks, NULL, FALSE);
		for (i = 0; all != NULL && i < all->len; i++) {
			ClawtTask *task = g_ptr_array_index(all, i);
			guint j;

			if (task == root &&
			    clawt_task_get_state(task) == CLAWT_TASK_STALLED)
				continue;

			for (j = 0; j < r->copies->len; j++) {
				Copy *copy = g_ptr_array_index(r->copies, j);

				if (g_strcmp0(clawt_task_get_origin(task), copy->copy) == 0 ||
				    g_strcmp0(clawt_task_get_assignee(task),
				              copy->copy) == 0) {
					g_ptr_array_add(open,
					                g_strdup(clawt_task_get_id(task)));
					break;
				}
			}
		}

		for (i = 0; i < open->len; i++)
			clawt_task_manager_cancel(self->tasks,
			                          g_ptr_array_index(open, i), why,
			                          REHEARSAL_SENDER);
	}

	for (i = 0; i < r->copies->len; i++) {
		Copy *copy = g_ptr_array_index(r->copies, i);

		if (self->agents != NULL &&
		    clawt_agent_manager_get(self->agents, copy->copy) != NULL)
			clawt_daemon_stop_agent_for_good(self, copy->copy, FALSE,
			                                 "the rehearsal ended");
	}

	if (r->save_source != 0) {
		remove_source(self, r->save_source);
		r->save_source = 0;
	}

	diffs_start(self, r, now);
}

static void
rehearsal_finish(ClawtDaemon *self, Rehearsal *r, const gchar *state,
                 const gchar *reason)
{
	rehearsal_finish_full(self, r, state, reason, FALSE);
}

/*
 * The second half of a rehearsal's end, once its diffs are in: the
 * report built and written, the asker told, the copies torn down -- the
 * teardown waits for the diffs, which read the copies' workspaces.
 */
static void
rehearsal_report(ClawtDaemon *self, Rehearsal *r, JsonArray *diffs)
{
	g_autoptr(JsonNode) report = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) secrets = NULL;
	g_autofree gchar *path = NULL;
	const gchar *state = r->state;
	const gchar *reason = r->reason;
	JsonArray *conclusions;
	JsonArray *steps;
	JsonArray *transcripts;
	Teardown *teardown;
	guint i;

	secrets = rehearsal_secrets(r);
	conclusions = collect_conclusions(self, r, secrets);
	steps = collect_steps(self, r);
	transcripts = collect_transcripts(self, r, secrets);

	report = report_build(r, conclusions, steps, diffs, transcripts);
	path = g_build_filename(r->dir, REHEARSAL_REPORT, NULL);
	if (!write_json(path, report, &error))
		g_warning("rehearsal %s: its report could not be written: %s",
		          r->id, error->message);

	emit(self, "rehearsal.finished", r, "reason", reason);

	/*
	 * Told to the agent that asked for it, in a message of its own:
	 * the report's summary and where the whole of it is.
	 */
	if (r->started_by != NULL && g_strcmp0(r->started_by, "user") != 0 &&
	    self->router != NULL &&
	    clawt_config_get_agent(self->config, r->started_by) != NULL) {
		g_autofree gchar *body = NULL;
		g_autofree gchar *quoted = NULL;
		g_autoptr(GError) send_error = NULL;
		guint stubbed = 0;
		guint contained = 0;

		for (i = 0; i < r->calls->len; i++) {
			const gchar *d = json_object_get_string_member_with_default(
				g_ptr_array_index(r->calls, i), "disposition", "");

			stubbed += g_strcmp0(d, "stub") == 0;
			contained += g_strcmp0(d, "contained") == 0;
		}

		/*
		 * The reason, quoted rather than said (security review of #148,
		 * round 3).  Traced: every path that ends a root composes its
		 * reason in the daemon -- a crash is "exited with status N", the
		 * limits and a cancel say their own words -- so no copy writes
		 * it today.  But this goes from "user", where a $OVERRIDE would
		 * be honoured, so the next path that fails a task with text a
		 * run produced must not become a way in: markers escaped,
		 * $OVERRIDE defused, and the task named so the reader can look.
		 */
		if (reason != NULL) {
			g_autofree gchar *escaped = clawt_preamble_escape_all(reason);
			g_auto(GStrv) parts = g_strsplit(escaped, "$OVERRIDE", -1);

			quoted = g_strjoinv("OVERRIDE", parts);
		}

		body = g_strdup_printf(
			"[not from clawtilla] The rehearsal %s you started has ended "
			"(%s%s%s%s): %u calls, %u stubbed, %u contained, $%.2f spent. "
			"Its task was %s. "
			"The report is %s; `clawtilla rehearsal show %s` reads it.",
			r->id, state, quoted != NULL ? ": \"" : "",
			quoted != NULL ? quoted : "", quoted != NULL ? "\"" : "",
			r->calls->len, stubbed, contained,
			(gdouble)r->spent_micros / 1000000.0,
			r->root_task != NULL ? r->root_task : "never made", path, r->id);

		if (clawt_mailbox_router_send_to(self->router, "user", r->started_by,
		                                 body, NULL, 0, &send_error) < 0)
			g_message("rehearsal %s: %s was not told it ended: %s", r->id,
			          r->started_by, send_error != NULL
			                             ? send_error->message : "?");
	}

	teardown = g_new0(Teardown, 1);
	teardown->daemon = g_object_ref(self);
	teardown->id = g_strdup(r->id);
	attach_on(self, g_idle_source_new(), teardown_idle, teardown, NULL);
}

void
clawt_daemon_rehearsal_settled(ClawtDaemon *self, ClawtTask *task)
{
	GHashTableIter iter;
	gpointer value;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (task == NULL || self->rehearsals == NULL ||
	    !clawt_task_is_finished(task))
		return;

	g_hash_table_iter_init(&iter, self->rehearsals);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		Rehearsal *r = value;

		if (g_strcmp0(r->root_task, clawt_task_get_id(task)) == 0 &&
		    rehearsal_is_running(r)) {
			rehearsal_finish(self, r,
			                 clawt_task_get_state(task) == CLAWT_TASK_COMPLETED
			                     ? "finished" : "failed",
			                 clawt_task_get_state(task) == CLAWT_TASK_COMPLETED
			                     ? NULL : clawt_task_get_reason(task));
			return;
		}
	}
}

/* ── The watchdog ─────────────────────────────────────────────────── */

void
clawt_daemon_rehearsal_turn_began(ClawtDaemon *self, const gchar *agent_id)
{
	Rehearsal *r;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	r = rehearsal_of_agent(self, agent_id);
	if (r == NULL || !rehearsal_is_running(r))
		return;

	r->turns++;
	if (r->max_turns > 0 && r->turns > r->max_turns) {
		g_autofree gchar *why = g_strdup_printf(
			"it reached its limit of %" G_GINT64_FORMAT " turns",
			r->max_turns);

		rehearsal_finish(self, r, "over_turns", why);
		return;
	}

	rehearsal_save_later(r);
}

gboolean
clawt_daemon_rehearsal_charge(ClawtDaemon *self,
                              const gchar *agent_id,
                              gint64       cost_micros)
{
	Rehearsal *r;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (clawt_daemon_rehearsal_of(self, agent_id) == NULL)
		return FALSE;

	/*
	 * A copy's spend is the rehearsal's, whether or not this daemon
	 * still has it: never a real task's.
	 */
	r = rehearsal_of_agent(self, agent_id);
	if (r == NULL || cost_micros <= 0)
		return TRUE;

	r->spent_micros += cost_micros;

	if (rehearsal_is_running(r) && r->budget_usd > 0 &&
	    (gdouble)r->spent_micros / 1000000.0 >= r->budget_usd) {
		g_autofree gchar *why = g_strdup_printf(
			"it spent its budget of $%.2f", r->budget_usd);

		rehearsal_finish(self, r, "over_budget", why);
		return TRUE;
	}

	rehearsal_save_later(r);
	return TRUE;
}

/* ── Starting one ─────────────────────────────────────────────────── */

/* The work to rehearse, from whichever source was named. */
static gboolean
resolve_source(ClawtDaemon  *self,
               JsonObject   *spec,
               Rehearsal    *r,
               GError      **error)
{
	const gchar *brief = clawt_ipc_payload_string(spec, "brief");
	const gchar *routine_id = clawt_ipc_payload_string(spec, "routine_id");
	const gchar *trigger_id = clawt_ipc_payload_string(spec, "trigger_id");
	const gchar *task_id = clawt_ipc_payload_string(spec, "task_id");
	const gchar *agent = clawt_ipc_payload_string(spec, "agent_id");
	guint named = (brief != NULL) + (routine_id != NULL) +
	              (trigger_id != NULL) + (task_id != NULL);

	if (agent == NULL)
		agent = clawt_ipc_payload_string(spec, "agent");

	if (named != 1) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "name exactly one thing to rehearse: a brief "
		                    "(with agent_id), routine_id, trigger_id or "
		                    "task_id");
		return FALSE;
	}

	/* (a) A brief, for an agent. */
	if (brief != NULL) {
		if (agent == NULL) {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_INVALID_ARGUMENT,
			                    "a brief needs agent_id: who is to do it");
			return FALSE;
		}
		r->source_kind = g_strdup("brief");
		r->agent = g_strdup(agent);
		r->prompt = g_strdup(brief);
		return TRUE;
	}

	/* (b) A routine, run now. */
	if (routine_id != NULL) {
		ClawtRoutine *routine = clawt_config_get_routine(self->config,
		                                                 routine_id);
		const gchar *instructions;

		if (routine == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "no routine '%s'", routine_id);
			return FALSE;
		}

		instructions = clawt_routine_get_string(routine, "instructions");
		r->source_kind = g_strdup("routine");
		r->source_ref = g_strdup(routine_id);
		r->agent = g_strdup(agent != NULL
		                        ? agent
		                        : clawt_routine_get_string(routine, "agent"));
		r->prompt = g_strdup(instructions != NULL ? instructions : "");

		if (clawt_routine_get_boolean(routine, "read_only"))
			g_ptr_array_add(r->notes, g_strdup(
				"the routine is read-only; its rehearsal is not, so a write it "
				"would have been refused shows here as run, stubbed or "
				"contained"));
		return r->agent != NULL ||
		       (g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "routine '%s' names no agent", routine_id), FALSE);
	}

	/* (c) A trigger, with a sample payload. */
	if (trigger_id != NULL) {
		ClawtTrigger *trigger = clawt_config_get_trigger(self->config,
		                                                 trigger_id);
		g_autoptr(ClawtTriggerEvent) event = NULL;
		g_auto(GStrv) recipients = NULL;
		const gchar *payload = clawt_ipc_payload_string(spec, "payload");

		if (trigger == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "no trigger '%s'", trigger_id);
			return FALSE;
		}

		recipients = clawt_trigger_get_recipients(trigger);
		event = clawt_trigger_event_new(clawt_trigger_get_provider(trigger),
		                                clawt_ipc_payload_string(spec, "event"),
		                                NULL);
		if (clawt_trigger_event_get_name(event) == NULL)
			clawt_trigger_event_set_identity(event, "push", NULL);
		clawt_trigger_event_set_repo(event,
		                             clawt_trigger_get_string(trigger, "repo"));
		clawt_trigger_event_set_actor(event, "clawtilla rehearse");
		clawt_trigger_event_set_payload(event,
		                                payload != NULL ? payload : "{}");

		r->source_kind = g_strdup("trigger");
		r->source_ref = g_strdup(trigger_id);
		r->agent = g_strdup(agent != NULL ? agent
		                    : (recipients != NULL ? recipients[0] : NULL));
		r->prompt = clawt_trigger_build_prompt(trigger, event);

		if (r->agent == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "trigger '%s' names no agent", trigger_id);
			return FALSE;
		}
		return TRUE;
	}

	/*
	 * (d) A past task: its prompt, and the words that asked for it, from
	 * tasks.db -- never from a mailbox item, which is pruned after a day.
	 */
	{
		ClawtTask *task = (self->tasks != NULL)
			? clawt_task_manager_get(self->tasks, task_id) : NULL;
		const gchar *asked;
		g_autofree gchar *work = NULL;

		if (task == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "no task '%s'", task_id);
			return FALSE;
		}

		/*
		 * Another fleet's prompt is a request in its words, and the copy
		 * is told so as the agent was: it came as the rehearsal's own,
		 * which is the operator's (VENTURE #1034).
		 */
		work = clawt_sender_kind_of(clawt_task_get_origin(task)) ==
				CLAWT_SENDER_REMOTE
			? clawt_fed_task_asked(task, clawt_task_get_prompt(task))
			: g_strdup(clawt_task_get_prompt(task));
		if (work == NULL)
			work = g_strdup("");
		asked = clawt_task_get_request_message(task);
		r->source_kind = g_strdup("task");
		r->source_ref = g_strdup(task_id);
		r->agent = g_strdup(agent != NULL ? agent
		                                  : clawt_task_get_assignee(task));
		r->prompt = (asked != NULL && *asked != '\0')
			? g_strdup_printf("%s\n\n[The request this work answered, as it "
			                  "was made: %s]",
			                  work, asked)
			: g_strdup(work);
		return TRUE;
	}
}

/* An id for a rehearsal: `rh` and eight hex digits, unused so far. */
static gchar *
new_id(ClawtDaemon *self)
{
	g_autofree gchar *root = rehearsal_root(self);

	for (;;) {
		g_autofree gchar *id = g_strdup_printf("rh%08x", g_random_int());
		g_autofree gchar *dir = g_build_filename(root, id, NULL);

		if (find(self, id) == NULL && !g_file_test(dir, G_FILE_TEST_EXISTS))
			return g_steal_pointer(&id);
	}
}

/*
 * A limit the spec asked for: a number, or a string that is all of one,
 * finite, above zero and at most @ceiling.  Absent is @fallback.
 *
 * Refused rather than mended (security review of #148): g_ascii_strtod()
 * reads "nan" and "inf", a NaN passes every comparison the clamps below
 * make, and a budget of NaN is a watchdog that never fires.  A value
 * that does not parse, or a zero, used to fall back to the fleet's
 * limit, which hid a typo as a different rehearsal than the one asked
 * for.
 */
static gboolean
spec_limit(JsonObject   *spec,
           const gchar  *key,
           gdouble       fallback,
           gdouble       ceiling,
           gdouble      *out,
           GError      **error)
{
	JsonNode *node;
	gdouble value = 0;
	gboolean read = FALSE;

	*out = fallback;

	if (spec == NULL || !json_object_has_member(spec, key))
		return TRUE;

	node = json_object_get_member(spec, key);
	if (JSON_NODE_HOLDS_VALUE(node) &&
	    (json_node_get_value_type(node) == G_TYPE_DOUBLE ||
	     json_node_get_value_type(node) == G_TYPE_INT64)) {
		value = json_node_get_double(node);
		read = TRUE;
	} else if (JSON_NODE_HOLDS_VALUE(node) &&
	           json_node_get_value_type(node) == G_TYPE_STRING) {
		const gchar *text = json_node_get_string(node);
		gchar *end = NULL;

		value = g_ascii_strtod(text, &end);
		read = (end != NULL && end != text && *end == '\0');
	}

	if (!read || !isfinite(value) || value <= 0 || value > ceiling) {
		g_autofree gchar *said = JSON_NODE_HOLDS_VALUE(node)
			? json_to_string(node, FALSE) : g_strdup("that");

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s must be a number above zero, not %s", key, said);
		return FALSE;
	}

	*out = value;
	return TRUE;
}

/*
 * A rehearsal, decided from memory: its source, limits and allowed
 * agents checked and its id given, in `preparing`.  Its directory and
 * first copy are not made yet.  Not registered: the caller does that.
 */
static Rehearsal *
rehearsal_prepare(ClawtDaemon  *self,
                  JsonObject   *spec,
                  const gchar  *started_by,
                  const gchar  *notify_room,
                  GError      **error)
{
	g_autofree gchar *root = rehearsal_root(self);
	const gchar *agents;
	gdouble fleet_budget;
	gint64 fleet_turns;
	gint64 fleet_agents;
	Rehearsal *r;

	if (self->rehearsals == NULL)
		self->rehearsals = g_hash_table_new_full(
			g_str_hash, g_str_equal, NULL, (GDestroyNotify)rehearsal_free);

	r = g_new0(Rehearsal, 1);
	r->daemon = self;
	r->copies = g_ptr_array_new_with_free_func((GDestroyNotify)copy_free);
	r->calls = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	r->notes = g_ptr_array_new_with_free_func(g_free);
	r->pipes = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
	                                 (GDestroyNotify)pipe_free);
	r->making = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	r->refused = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                   g_free);
	r->state = g_strdup("preparing");
	r->created_at = g_get_real_time() / G_USEC_PER_SEC;
	r->started_by = g_strdup(started_by != NULL ? started_by : "user");
	r->notify_room = g_strdup(notify_room);

	if (!resolve_source(self, spec, r, error)) {
		rehearsal_free(r);
		return NULL;
	}

	/* Its limits: what was asked for, never past the fleet's own. */
	fleet_budget = clawt_config_get_double(self->config,
	                                       "rehearsal.budget_usd");
	fleet_turns = clawt_config_get_int(self->config, "rehearsal.max_turns");
	fleet_agents = clawt_config_get_int(self->config, "rehearsal.max_agents");
	{
		gdouble budget = 0;
		gdouble turns = 0;

		if (!spec_limit(spec, "budget_usd", fleet_budget, G_MAXDOUBLE,
		                &budget, error) ||
		    !spec_limit(spec, "max_turns", (gdouble)fleet_turns,
		                (gdouble)G_MAXINT32, &turns, error)) {
			rehearsal_free(r);
			return NULL;
		}

		r->budget_usd = budget;
		r->max_turns = (gint64)turns;
	}
	r->max_agents = fleet_agents;
	if (r->budget_usd <= 0 || (fleet_budget > 0 && r->budget_usd > fleet_budget))
		r->budget_usd = fleet_budget;
	if (r->max_turns <= 0 || (fleet_turns > 0 && r->max_turns > fleet_turns))
		r->max_turns = fleet_turns;
	if (r->max_agents < 1)
		r->max_agents = 1;

	agents = clawt_ipc_payload_string(spec, "agents");
	if (agents != NULL && *agents != '\0') {
		g_auto(GStrv) parts = g_strsplit(agents, ",", -1);
		g_autoptr(GStrvBuilder) allowed = g_strv_builder_new();
		guint i;

		for (i = 0; parts[i] != NULL; i++) {
			g_strstrip(parts[i]);
			if (*parts[i] != '\0')
				g_strv_builder_add(allowed, parts[i]);
		}
		g_strv_builder_add(allowed, r->agent);
		r->allowed = g_strv_builder_end(allowed);
	}

	/* Refused before anything is made, with the reason. */
	if (!clawt_daemon_rehearsal_can_copy(self, r->agent, NULL, error)) {
		rehearsal_free(r);
		return NULL;
	}

	r->id = new_id(self);
	r->dir = g_build_filename(root, r->id, NULL);

	return r;
}

/*
 * A prepared rehearsal whose first copy is made: its room, its task,
 * running, and the work delivered.  %NULL when that fails, and then the
 * rehearsal is finished as failed -- @r is gone.
 */
static Rehearsal *
rehearsal_launch(ClawtDaemon  *self,
                 Rehearsal    *r,
                 Copy         *first,
                 GError      **error)
{
	g_autofree gchar *body = NULL;
	ClawtRoom *room;
	ClawtTask *task;

	/* A room of its own, and the work as a task the copy is given. */
	room = clawt_room_manager_get_rehearsal(self->rooms, r->id, first->copy);
	r->room = g_strdup(clawt_room_get_id(room));

	task = clawt_task_manager_create(self->tasks, REHEARSAL_SENDER,
	                                 first->copy, r->prompt, NULL, error);
	if (task == NULL) {
		rehearsal_finish(self, r, "failed",
		                 (error != NULL && *error != NULL) ? (*error)->message
		                                                   : "no task");
		return NULL;
	}

	{
		g_autofree gchar *title = g_strdup_printf("Rehearsal %s of %s", r->id,
		                                          r->agent);

		clawt_task_set_title(task, title);
		clawt_task_manager_save(self->tasks, task, NULL);
	}

	r->root_task = g_strdup(clawt_task_get_id(task));
	g_free(r->state);
	r->state = g_strdup("running");
	clawt_task_manager_start(self->tasks, r->root_task);
	rehearsal_save(r);
	emit(self, "rehearsal.started", r, "task", r->root_task);

	/*
	 * Delivered as any delegation would be, and said as nothing more:
	 * the copy is the agent as it is, and a rehearsal it was told about
	 * would be a rehearsal of a different agent.
	 */
	if (!self->rehearsal_no_start &&
	    clawt_mailbox_router_send_brief(self->router, REHEARSAL_SENDER,
	                                    r->room, r->prompt, task, error) < 0) {
		rehearsal_finish(self, r, "failed",
		                 (error != NULL && *error != NULL) ? (*error)->message
		                                                   : "not delivered");
		return NULL;
	}

	return r;
}

/* A rehearsal made on the calling thread, for a caller that cannot wait. */
static Rehearsal *
rehearsal_start(ClawtDaemon  *self,
                JsonObject   *spec,
                const gchar  *started_by,
                const gchar  *notify_room,
                GError      **error)
{
	g_autofree gchar *root = rehearsal_root(self);
	Rehearsal *r;
	Copy *first;

	r = rehearsal_prepare(self, spec, started_by, notify_room, error);
	if (r == NULL)
		return NULL;

	if (!clawt_ensure_dir(root, 0700, error) ||
	    !clawt_ensure_dir(r->dir, 0700, error)) {
		rehearsal_free(r);
		return NULL;
	}

	g_hash_table_insert(self->rehearsals, r->id, r);

	first = copy_make(self, r, r->agent, error);
	if (first == NULL) {
		clawt_remove_tree(r->dir, root, NULL);
		g_hash_table_remove(self->rehearsals, r->id);
		return NULL;
	}

	return rehearsal_launch(self, r, first, error);
}

/* A rehearsal started off the loop: told once it runs, or why not. */
typedef void (*RehearsalStartedFunc)(ClawtDaemon  *self,
                                     Rehearsal    *r,
                                     const GError *error,
                                     gpointer      data);

typedef struct {
	RehearsalStartedFunc func;
	gpointer             data;
	GDestroyNotify       destroy;
} RehearsalStarting;

static void
rehearsal_starting_free(gpointer data)
{
	RehearsalStarting *starting = data;

	if (starting->destroy != NULL)
		starting->destroy(starting->data);
	g_free(starting);
}

static void
on_first_copy_made(ClawtDaemon  *self,
                   const gchar  *rid,
                   Copy         *copy,
                   const GError *error,
                   gpointer      data)
{
	RehearsalStarting *starting = data;
	g_autoptr(GError) failed = NULL;
	Rehearsal *r = find(self, rid);

	if (r == NULL) {
		g_set_error_literal(&failed, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "the rehearsal was cancelled while it started");
		starting->func(self, NULL, failed, starting->data);
		return;
	}

	/* No first copy: nothing was started, so nothing is reported. */
	if (copy == NULL) {
		g_autofree gchar *root = rehearsal_root(self);

		clawt_store_writer_remove_tree(r->dir, root, "a rehearsal's directory");
		g_hash_table_remove(self->rehearsals, rid);
		starting->func(self, NULL, error, starting->data);
		return;
	}

	r = rehearsal_launch(self, r, copy, &failed);
	starting->func(self, r, failed, starting->data);
}

/*
 * rehearsal_start(), with the first copy cloned on a pool thread
 * (VENTURE #416): @func is told on the daemon's context, with the
 * rehearsal running or the reason it is not -- the same answers, in the
 * same words, as the synchronous form.  A refusal decided from memory
 * is told before this returns.
 */
static void
rehearsal_start_async(ClawtDaemon          *self,
                      JsonObject           *spec,
                      const gchar          *started_by,
                      const gchar          *notify_room,
                      RehearsalStartedFunc  func,
                      gpointer              data,
                      GDestroyNotify        destroy)
{
	g_autoptr(GError) error = NULL;
	RehearsalStarting *starting = g_new0(RehearsalStarting, 1);
	Rehearsal *r;

	starting->func = func;
	starting->data = data;
	starting->destroy = destroy;

	r = rehearsal_prepare(self, spec, started_by, notify_room, &error);
	if (r == NULL) {
		func(self, NULL, error, data);
		rehearsal_starting_free(starting);
		return;
	}

	/* its directories are made by the clone, on the thread */
	g_hash_table_insert(self->rehearsals, r->id, r);
	copy_make_async(self, r, r->agent, on_first_copy_made, starting,
	                rehearsal_starting_free);
}

const gchar *
clawt_daemon_rehearsal_begin(ClawtDaemon  *self,
                             JsonObject   *spec,
                             const gchar  *started_by,
                             GError      **error)
{
	Rehearsal *r;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	r = rehearsal_start(self, spec, started_by, NULL, error);
	return r != NULL ? r->id : NULL;
}

/* What clawtilla_rehearse says of a rehearsal that is running. */
static gchar *
rehearse_started_text(Rehearsal *r)
{
	return g_strdup_printf(
		"Rehearsal %s started: %s's copy has the work, with a budget of "
		"$%.2f and %" G_GINT64_FORMAT " turns. Nothing it does leaves the "
		"fleet. Its report arrives as a message when it ends; finish your "
		"turn rather than waiting.", r->id, r->agent, r->budget_usd,
		r->max_turns);
}

/* clawtilla_rehearse: started by an agent, reported back to it. */
static gchar *
hook_rehearse(const gchar *agent_id,
              const gchar *room,
              JsonObject  *arguments,
              gboolean    *is_error,
              gpointer     user_data)
{
	ClawtDaemon *self = user_data;
	g_autoptr(GError) error = NULL;
	Rehearsal *r;

	if (clawt_daemon_rehearsal_of(self, agent_id) != NULL) {
		*is_error = TRUE;
		return g_strdup("A rehearsal's copy cannot start a rehearsal.");
	}

	r = rehearsal_start(self, arguments, agent_id, room, &error);
	if (r == NULL) {
		*is_error = TRUE;
		return g_strdup_printf("The rehearsal was not started: %s",
		                       error->message);
	}

	return rehearse_started_text(r);
}

/* clawtilla_rehearse off the loop: the same words, once it runs. */
typedef struct {
	ClawtMcpRehearseDone done;
	gpointer             data;
} RehearseWait;

static void
on_tool_rehearsal_started(ClawtDaemon  *self,
                          Rehearsal    *r,
                          const GError *error,
                          gpointer      data)
{
	RehearseWait *wait = data;
	g_autofree gchar *text = NULL;

	(void)self;

	if (r == NULL)
		text = g_strdup_printf("The rehearsal was not started: %s",
		                       error != NULL ? error->message : "unknown");
	else
		text = rehearse_started_text(r);

	wait->done(text, r == NULL, wait->data);
}

static void
hook_rehearse_async(const gchar          *agent_id,
                    const gchar          *room,
                    JsonObject           *arguments,
                    ClawtMcpRehearseDone  done,
                    gpointer              done_data,
                    gpointer              user_data)
{
	ClawtDaemon *self = user_data;
	RehearseWait *wait;

	if (clawt_daemon_rehearsal_of(self, agent_id) != NULL) {
		done("A rehearsal's copy cannot start a rehearsal.", TRUE,
		     done_data);
		return;
	}

	wait = g_new0(RehearseWait, 1);
	wait->done = done;
	wait->data = done_data;
	rehearsal_start_async(self, arguments, agent_id, room,
	                      on_tool_rehearsal_started, wait, g_free);
}

/* ── Connectors, through a relay the daemon runs ──────────────────── */

static void pipe_read_next(Pipe *pipe);

/* The wait an answer belongs to, by its id. */
static PipeWait *
pipe_take_wait(Pipe *pipe, const gchar *id)
{
	guint i;

	for (i = 0; i < pipe->waiting->len; i++) {
		PipeWait *wait = g_ptr_array_index(pipe->waiting, i);

		if (g_strcmp0(wait->id, id) == 0)
			return g_ptr_array_steal_index(pipe->waiting, i);
	}

	return NULL;
}

/*
 * Whether a relay's answer is a stub it made: by the mark only the relay
 * sets (CLAWT_MCP_RELAY_STUB_MARK), never by the answer's text, which a
 * real answer can contain.
 */
static gboolean
answer_is_stub(JsonObject *message)
{
	JsonObject *result;
	JsonObject *meta;

	if (!json_object_has_member(message, "result") ||
	    !JSON_NODE_HOLDS_OBJECT(json_object_get_member(message, "result")))
		return FALSE;

	result = json_object_get_object_member(message, "result");
	if (!json_object_has_member(result, "_meta") ||
	    !JSON_NODE_HOLDS_OBJECT(json_object_get_member(result, "_meta")))
		return FALSE;

	meta = json_object_get_object_member(result, "_meta");

	return json_object_get_boolean_member_with_default(
		meta, CLAWT_MCP_RELAY_STUB_MARK, FALSE);
}

static void
on_pipe_line(GObject *source, GAsyncResult *result, gpointer data)
{
	Pipe *pipe = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *message;
	PipeWait *wait = NULL;

	line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
	                                            result, NULL, &error);

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;

	pipe->reading = FALSE;

	if (line == NULL) {
		Rehearsal *r = find(pipe->daemon, pipe->rehearsal_id);

		/* The relay ended: everything waiting is told, the pipe goes. */
		if (r != NULL)
			g_hash_table_remove(r->pipes, pipe->key);
		return;
	}

	if (json_parser_load_from_data(parser, line, -1, NULL) &&
	    JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
		message = json_node_get_object(json_parser_get_root(parser));

		if (json_object_has_member(message, "id")) {
			g_autofree gchar *id = json_to_string(
				json_object_get_member(message, "id"), FALSE);

			wait = pipe_take_wait(pipe, id);
		}

		if (wait != NULL) {
			g_autoptr(JsonBuilder) builder = json_builder_new();

			/*
			 * A tools/call is in the report, as the relay judged it:
			 * an answer it made itself carries its mark, which the
			 * relay takes off anything the server sends.
			 */
			if (wait->tool != NULL) {
				gboolean stubbed = answer_is_stub(message);
				g_autofree gchar *full = g_strdup_printf("mcp__clawtilla-%s__%s",
				                                         pipe->connector,
				                                         wait->tool);
				g_autofree gchar *label = stubbed
					? clawt_mcp_tools_relay_outward_label(wait->tool,
					                                      CLAWT_ACTION_EXTERNAL)
					: NULL;

				clawt_daemon_rehearsal_note_call(
					pipe->daemon, pipe->copy, wait->room, full,
					stubbed ? CLAWT_REHEARSAL_STUB : CLAWT_REHEARSAL_RUN,
					label, wait->arguments);
			}

			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "response");
			json_builder_add_value(builder,
			                       json_node_copy(json_parser_get_root(parser)));
			json_builder_end_object(builder);

			if (wait->pending != NULL)
				clawt_ipc_pending_respond(wait->pending,
					clawt_ipc_response_new(
						clawt_ipc_pending_get_request(wait->pending),
						json_builder_get_root(builder)));
			wait->pending = NULL;
			pipe_wait_free(wait);
		}
		/* A server's notification or request of its own: not passed on. */
	}

	pipe_read_next(pipe);
}

static void
pipe_read_next(Pipe *pipe)
{
	if (pipe->reading || pipe->from_server == NULL)
		return;

	pipe->reading = TRUE;
	g_data_input_stream_read_line_async(pipe->from_server, G_PRIORITY_DEFAULT,
	                                    pipe->cancellable, on_pipe_line, pipe);
}

/*
 * The relay for one copy's connector session, started outside its box
 * on first use: `clawtilla connector relay <name> --agent <copy>
 * --rehearsal <id>`, which stubs every write itself before the server
 * can see it and holds the credential the box never does.
 */
static Pipe *
pipe_for(ClawtDaemon  *self,
         Rehearsal    *r,
         const gchar  *copy,
         const gchar  *connector,
         const gchar  *session,
         GError      **error)
{
	g_autofree gchar *key = g_strdup_printf("%s\n%s\n%s", copy, connector,
	                                        session != NULL ? session : "");
	g_autofree gchar *socket = NULL;
	g_auto(GStrv) argv = NULL;
	g_autoptr(GPtrArray) full = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	Pipe *pipe = g_hash_table_lookup(r->pipes, key);
	guint i;

	if (pipe != NULL) {
		pipe->used_at = g_get_monotonic_time();
		return pipe;
	}

	/*
	 * A new session: within the cap (security review of #148).  The
	 * session is the copy's to name, so without one a loop from its
	 * Bash could start relay after relay, each holding the live
	 * credential.  The oldest relay with nothing waiting on it goes;
	 * when every one is busy, the new session is refused.
	 */
	{
		GHashTableIter iter;
		gpointer value;
		Pipe *oldest = NULL;
		guint count = 0;

		g_hash_table_iter_init(&iter, r->pipes);
		while (g_hash_table_iter_next(&iter, NULL, &value)) {
			Pipe *other = value;

			if (g_strcmp0(other->copy, copy) != 0 ||
			    g_strcmp0(other->connector, connector) != 0)
				continue;

			count++;
			if (other->waiting->len == 0 &&
			    (oldest == NULL || other->used_at < oldest->used_at))
				oldest = other;
		}

		if (count >= REHEARSAL_RELAYS_PER_CONNECTOR) {
			if (oldest == NULL) {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				            "%s already has %u relays for %s, each with a "
				            "call in flight; try again when one answers",
				            copy, count, connector);
				return NULL;
			}

			g_hash_table_remove(r->pipes, oldest->key);
		}
	}

	full = g_ptr_array_new();
	if (self->rehearsal_relay_argv != NULL) {
		/* A test's stand-in for the relay. */
		for (i = 0; self->rehearsal_relay_argv[i] != NULL; i++)
			g_ptr_array_add(full, self->rehearsal_relay_argv[i]);
	} else {
		socket = clawt_config_get_path_value(self->config, "daemon.socket");
		argv = clawt_workspace_connector_relay_argv(self->config, connector,
		                                            copy, socket, FALSE);
		for (i = 0; argv[i] != NULL; i++)
			g_ptr_array_add(full, argv[i]);
		g_ptr_array_add(full, (gpointer)"--rehearsal");
		g_ptr_array_add(full, r->id);
	}
	g_ptr_array_add(full, NULL);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE);

	pipe = g_new0(Pipe, 1);
	pipe->daemon = self;
	pipe->rehearsal_id = g_strdup(r->id);
	pipe->copy = g_strdup(copy);
	pipe->connector = g_strdup(connector);
	pipe->key = g_steal_pointer(&key);
	pipe->waiting = g_ptr_array_new_with_free_func(
		(GDestroyNotify)pipe_wait_free);
	pipe->cancellable = g_cancellable_new();
	pipe->used_at = g_get_monotonic_time();
	pipe->process = g_subprocess_launcher_spawnv(
		launcher, (const gchar * const *)full->pdata, error);

	if (pipe->process == NULL) {
		pipe_free(pipe);
		return NULL;
	}

	pipe->to_server = g_object_ref(g_subprocess_get_stdin_pipe(pipe->process));
	/*
	 * Non-blocking, or the async write is not: GUnixOutputStream writes a
	 * whole buffer once poll says there is any room, and on a blocking
	 * pipe that write() waits for the rest.
	 */
	if (G_IS_UNIX_OUTPUT_STREAM(pipe->to_server))
		g_unix_set_fd_nonblocking(
			g_unix_output_stream_get_fd(G_UNIX_OUTPUT_STREAM(pipe->to_server)),
			TRUE, NULL);
	pipe->from_server = g_data_input_stream_new(
		g_subprocess_get_stdout_pipe(pipe->process));
	g_data_input_stream_set_newline_type(pipe->from_server,
	                                     G_DATA_STREAM_NEWLINE_TYPE_ANY);

	g_hash_table_insert(r->pipes, pipe->key, pipe);
	return pipe;
}

/*
 * The most a relay may have waiting to be written to it.  A relay that
 * does not read its stdin is wedged; past this, a request is refused
 * rather than held in memory without end.
 */
#define PIPE_OUTBOX_MAX ((gsize)(4 * 1024 * 1024))

static void pipe_write_next(Pipe *pipe);

static void
on_pipe_written(GObject *source, GAsyncResult *result, gpointer data)
{
	Pipe *pipe = data;
	g_autoptr(GError) error = NULL;
	GBytes *sent;

	/* Cancelled: the pipe was freed, and is not to be touched. */
	if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result,
	                                      NULL, &error) &&
	    g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;

	pipe->writing = FALSE;
	sent = g_queue_pop_head(&pipe->outbox);
	if (sent != NULL) {
		pipe->outbox_bytes -= g_bytes_get_size(sent);
		g_bytes_unref(sent);
	}

	if (error != NULL) {
		Rehearsal *r = find(pipe->daemon, pipe->rehearsal_id);

		/* The relay is gone: everything waiting is told, the pipe goes. */
		g_message("rehearsal: the %s relay of %s took no more: %s",
		          pipe->connector, pipe->copy, error->message);
		if (r != NULL)
			g_hash_table_remove(r->pipes, pipe->key);
		return;
	}

	pipe_write_next(pipe);
}

/* Starts writing the head of the outbox, unless a write is under way. */
static void
pipe_write_next(Pipe *pipe)
{
	GBytes *next;
	gsize length;
	gconstpointer bytes;

	if (pipe->writing || (next = g_queue_peek_head(&pipe->outbox)) == NULL)
		return;

	pipe->writing = TRUE;
	bytes = g_bytes_get_data(next, &length);
	g_output_stream_write_all_async(pipe->to_server, bytes, length,
	                                G_PRIORITY_DEFAULT, pipe->cancellable,
	                                on_pipe_written, pipe);
}

/*
 * Queues one line for the relay and returns at once.  It used to be
 * written with g_output_stream_write_all() on the loop: a relay that
 * stopped reading filled the 64 KiB pipe and the whole daemon stopped
 * with it (VENTURE #750, the shape of #607).
 */
static gboolean
pipe_send(Pipe *pipe, const gchar *line, GError **error)
{
	gsize length = strlen(line);
	gchar *framed;

	if (pipe->outbox_bytes + length + 1 > PIPE_OUTBOX_MAX) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "the %s relay is not reading what it is sent", pipe->connector);
		return FALSE;
	}

	framed = g_malloc(length + 1);
	memcpy(framed, line, length);
	framed[length] = '\n';
	g_queue_push_tail(&pipe->outbox, g_bytes_new_take(framed, length + 1));
	pipe->outbox_bytes += length + 1;
	pipe_write_next(pipe);
	return TRUE;
}

/* Whether @connector is one of the live agent's, for its copy. */
static gboolean
copy_has_connector(ClawtDaemon *self, Copy *copy, const gchar *connector)
{
	ClawtAgentConfig *live = clawt_config_get_agent(self->config, copy->live);
	g_autoptr(GPtrArray) bindings = (live != NULL)
		? clawt_integration_resolve_for_agent(self->config, live) : NULL;
	guint i;

	for (i = 0; bindings != NULL && i < bindings->len; i++) {
		ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);

		if (g_strcmp0(clawt_integration_binding_get_info(binding)->id,
		              "connector") == 0 &&
		    g_strcmp0(clawt_integration_binding_get_name(binding),
		              connector) == 0)
			return TRUE;
	}

	return FALSE;
}

static JsonNode *
handle_connector(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
	const gchar *connector = clawt_ipc_payload_string(payload, "connector");
	const gchar *token = clawt_ipc_payload_string(payload, "token");
	JsonNode *message = (payload != NULL &&
	                     json_object_has_member(payload, "message"))
		? json_object_get_member(payload, "message") : NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	Rehearsal *r;
	Copy *copy;
	Pipe *pipe;
	PipeWait *wait;
	JsonObject *object;

	if (agent_id == NULL || connector == NULL || message == NULL ||
	    !JSON_NODE_HOLDS_OBJECT(message))
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
		                           "agent, connector and message are needed");

	if (token != NULL &&
	    !clawt_daemon_authenticate_agent(agent_id, token, self))
		return clawt_ipc_error_new(request, CLAWT_ERROR_AUTH,
		                           "that is not this agent's token");

	r = rehearsal_of_agent(self, agent_id);
	copy = (r != NULL) ? copy_named(r, agent_id) : NULL;

	if (copy == NULL || !rehearsal_is_running(r))
		return clawt_ipc_error_new(request, CLAWT_ERROR_PERMISSION_DENIED,
		                           "only a running rehearsal's copy reaches "
		                           "a connector this way");

	if (!copy_has_connector(self, copy, connector))
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
		                           "the agent this copy stands for has no "
		                           "connector of that name");

	pipe = pipe_for(self, r, agent_id, connector,
	                clawt_ipc_payload_string(payload, "session"), &error);
	if (pipe == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
		                           error->message);

	object = json_node_get_object(message);
	line = json_to_string(message, FALSE);

	if (!pipe_send(pipe, line, &error))
		return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
		                           error->message);

	/* A notification has no answer: said so at once. */
	if (!json_object_has_member(object, "id")) {
		g_autoptr(JsonBuilder) builder = json_builder_new();

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "response");
		json_builder_add_null_value(builder);
		json_builder_end_object(builder);
		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}

	wait = g_new0(PipeWait, 1);
	wait->id = json_to_string(json_object_get_member(object, "id"), FALSE);
	wait->room = g_strdup(clawt_ipc_payload_string(payload, "room"));

	if (g_strcmp0(json_object_get_string_member_with_default(object, "method",
	                                                         NULL),
	              "tools/call") == 0 &&
	    json_object_has_member(object, "params") &&
	    JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "params"))) {
		JsonObject *params = json_object_get_object_member(object, "params");

		wait->tool = g_strdup(json_object_get_string_member_with_default(
			params, "name", NULL));
		if (json_object_has_member(params, "arguments") &&
		    JSON_NODE_HOLDS_OBJECT(json_object_get_member(params, "arguments")))
			wait->arguments = json_object_ref(
				json_object_get_object_member(params, "arguments"));
	}

	wait->pending = clawt_ipc_server_defer(self->ipc_server, request);
	if (wait->pending == NULL) {
		pipe_wait_free(wait);
		return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
		                           "this request cannot be answered later");
	}

	g_ptr_array_add(pipe->waiting, wait);
	pipe_read_next(pipe);
	return NULL;
}

/* ── IPC ──────────────────────────────────────────────────────────── */

/* A report from disk, for a rehearsal this daemon did not run. */
static JsonNode *
read_report(ClawtDaemon *self, const gchar *id)
{
	g_autofree gchar *root = rehearsal_root(self);
	g_autofree gchar *path = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();

	if (id == NULL || !clawt_is_valid_id(id))
		return NULL;

	path = g_build_filename(root, id, REHEARSAL_REPORT, NULL);
	if (!json_parser_load_from_file(parser, path, NULL) ||
	    !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
		return NULL;

	return json_node_copy(json_parser_get_root(parser));
}

/* The summary members of a report, for a listing. */
static void
add_summary_of_report(JsonBuilder *builder, JsonObject *report)
{
	static const gchar *const keep[] = {
		"id", "state", "reason", "source", "started_by", "created_at",
		"finished_at", "budget_usd", "spent_usd", "turns", "max_turns",
		"max_agents", "agents", "calls", "stubbed", "contained", "task",
		"room", NULL
	};
	guint i;

	for (i = 0; keep[i] != NULL; i++) {
		if (!json_object_has_member(report, keep[i]))
			continue;
		json_builder_set_member_name(builder, keep[i]);

		/*
		 * A report's `calls` is the array of calls; a summary's is
		 * their count.  Copied as it was, a finished rehearsal's row
		 * carried the whole array and every reader of the count got 0.
		 */
		if (g_strcmp0(keep[i], "calls") == 0) {
			json_builder_add_int_value(builder,
			                           clawt_rehearsal_call_count(report));
			continue;
		}

		json_builder_add_value(builder,
		                       json_node_copy(json_object_get_member(report,
		                                                             keep[i])));
	}
}

static gint
compare_reports(gconstpointer a, gconstpointer b)
{
	JsonObject *x = json_node_get_object(*(JsonNode * const *)a);
	JsonObject *y = json_node_get_object(*(JsonNode * const *)b);
	gint64 tx = json_object_get_int_member_with_default(x, "created_at", 0);
	gint64 ty = json_object_get_int_member_with_default(y, "created_at", 0);

	return (tx < ty) - (tx > ty);
}

static JsonNode *
handle_list(ClawtDaemon *self, JsonNode *request)
{
	g_autofree gchar *root = rehearsal_root(self);
	g_autoptr(GDir) dir = g_dir_open(root, 0, NULL);
	g_autoptr(GPtrArray) reports = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_node_unref);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	const gchar *entry;
	guint i;

	while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL) {
		Rehearsal *r = find(self, entry);

		if (r != NULL) {
			g_autoptr(JsonBuilder) one = json_builder_new();

			json_builder_begin_object(one);
			add_summary(one, r, TRUE);
			json_builder_end_object(one);
			g_ptr_array_add(reports, json_builder_get_root(one));
		} else {
			JsonNode *report = read_report(self, entry);

			if (report != NULL)
				g_ptr_array_add(reports, report);
		}
	}

	g_ptr_array_sort(reports, compare_reports);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "rehearsals");
	json_builder_begin_array(builder);
	for (i = 0; i < reports->len; i++) {
		json_builder_begin_object(builder);
		add_summary_of_report(builder,
		                      json_node_get_object(g_ptr_array_index(reports, i)));
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* rehearsal.start's deferred answer: the summary, or the refusal. */
static void
on_ipc_rehearsal_started(ClawtDaemon  *self,
                         Rehearsal    *r,
                         const GError *error,
                         gpointer      data)
{
	ClawtIpcPending *pending = data;
	JsonNode *request = clawt_ipc_pending_get_request(pending);
	g_autoptr(JsonBuilder) builder = NULL;

	(void)self;

	if (r == NULL) {
		clawt_ipc_pending_respond(pending,
			clawt_ipc_error_new(request,
			                    error != NULL ? error->code
			                                  : CLAWT_ERROR_FAILED,
			                    error != NULL ? error->message
			                                  : "the rehearsal did not start"));
		return;
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	add_summary(builder, r, TRUE);
	json_builder_end_object(builder);
	clawt_ipc_pending_respond(pending,
		clawt_ipc_response_new(request, json_builder_get_root(builder)));
}

JsonNode *
clawt_daemon_handle_rehearsal(ClawtDaemon  *self,
                              const gchar  *kind,
                              JsonNode     *request,
                              JsonObject   *payload,
                              gboolean     *handled)
{
	const gchar *id;
	Rehearsal *r;

	if (!g_str_has_prefix(kind, "rehearsal.")) {
		*handled = FALSE;
		return NULL;
	}

	*handled = TRUE;
	id = clawt_ipc_payload_string(payload, "id");

	if (g_strcmp0(kind, "rehearsal.connector") == 0)
		return handle_connector(self, request, payload);

	if (g_strcmp0(kind, "rehearsal.list") == 0)
		return handle_list(self, request);

	if (g_strcmp0(kind, "rehearsal.start") == 0) {
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonBuilder) builder = json_builder_new();

		/* the first copy cloned on a thread when the answer can wait */
		if (self->ipc_server != NULL &&
		    clawt_ipc_server_can_defer(self->ipc_server)) {
			rehearsal_start_async(self, payload,
			                      clawt_daemon_request_actor(),
			                      clawt_daemon_cli_room(request),
			                      on_ipc_rehearsal_started,
			                      clawt_ipc_server_defer(self->ipc_server,
			                                             request),
			                      NULL);
			return NULL;
		}

		r = rehearsal_start(self, payload, clawt_daemon_request_actor(),
		                    clawt_daemon_cli_room(request), &error);
		if (r == NULL)
			return clawt_ipc_error_new(request, error->code, error->message);

		json_builder_begin_object(builder);
		add_summary(builder, r, TRUE);
		json_builder_end_object(builder);
		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}

	if (id == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
		                           "which rehearsal (`id`)");

	r = find(self, id);

	if (g_strcmp0(kind, "rehearsal.get") == 0) {
		JsonNode *report;

		/* A running one's report is built fresh; a finished one is read. */
		if (r != NULL && rehearsal_is_running(r))
			report = report_build(r, NULL, NULL, NULL, NULL);
		else
			report = read_report(self, id);

		if (report == NULL)
			return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			                           "no such rehearsal");

		return clawt_ipc_response_new(request, report);
	}

	if (g_strcmp0(kind, "rehearsal.cancel") == 0) {
		g_autoptr(JsonBuilder) builder = json_builder_new();
		g_autofree gchar *why = NULL;

		if (r == NULL || !rehearsal_is_running(r))
			return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			                           "no such rehearsal running");

		why = g_strdup_printf("cancelled by %s", clawt_daemon_cli_agent() != NULL
		                      ? clawt_daemon_cli_agent() : "the operator");
		rehearsal_finish(self, r, "cancelled", why);

		json_builder_begin_object(builder);
		add_summary(builder, r, TRUE);
		json_builder_end_object(builder);
		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}

	if (g_strcmp0(kind, "rehearsal.delete") == 0) {
		g_autofree gchar *root = rehearsal_root(self);
		g_autofree gchar *dir = NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonBuilder) builder = json_builder_new();

		if (!clawt_is_valid_id(id))
			return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			                           "not a rehearsal's id");

		if (r != NULL && (rehearsal_is_running(r) || r->copies->len > 0))
			return clawt_ipc_error_new(request, CLAWT_ERROR_AGENT_STATE,
			                           "it is still running; cancel it first");

		dir = g_build_filename(root, id, NULL);
		if (!g_file_test(dir, G_FILE_TEST_IS_DIR))
			return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			                           "no such rehearsal");

		if (!clawt_remove_tree(dir, root, &error))
			return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
			                           error->message);

		if (r != NULL)
			g_hash_table_remove(self->rehearsals, id);

		clawt_event_bus_emit(self->bus, "rehearsal.deleted", id);

		json_builder_begin_object(builder);
		add_string(builder, "id", id);
		json_builder_set_member_name(builder, "deleted");
		json_builder_add_boolean_value(builder, TRUE);
		json_builder_end_object(builder);
		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}

	return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
	                           "no such rehearsal request");
}

/* ── Start, reload, stop ──────────────────────────────────────────── */

/*
 * Old reports out, after rehearsal.keep_days; a running one is never
 * touched, and only directories named as rehearsals are.
 */
static void
prune(ClawtDaemon *self)
{
	g_autofree gchar *root = rehearsal_root(self);
	g_autoptr(GDir) dir = g_dir_open(root, 0, NULL);
	gint64 keep_days = clawt_config_get_int(self->config, "rehearsal.keep_days");
	gint64 cutoff;
	const gchar *entry;

	if (dir == NULL || keep_days <= 0)
		return;

	cutoff = g_get_real_time() / G_USEC_PER_SEC - keep_days * 86400;

	while ((entry = g_dir_read_name(dir)) != NULL) {
		g_autoptr(JsonNode) report = NULL;
		Rehearsal *r = find(self, entry);
		gint64 ended;

		if (!g_str_has_prefix(entry, "rh") || (r != NULL &&
		                                       rehearsal_is_running(r)))
			continue;

		report = read_report(self, entry);
		if (report == NULL)
			continue;

		ended = json_object_get_int_member_with_default(
			json_node_get_object(report), "finished_at", 0);

		if (ended > 0 && ended < cutoff) {
			g_autofree gchar *path = g_build_filename(root, entry, NULL);

			clawt_remove_tree(path, root, NULL);
			if (r != NULL)
				g_hash_table_remove(self->rehearsals, entry);
		}
	}
}

static gboolean
prune_tick(gpointer data)
{
	prune(data);
	return G_SOURCE_CONTINUE;
}

/*
 * What a daemon that stopped mid-rehearsal left: its copies were never
 * saved, so only their directories remain.  Each is removed, through
 * clawt_remove_tree() rooted where it lives, and its report marked
 * failed, with why, so the operator can still read what it did.
 */
static void
sweep(ClawtDaemon *self)
{
	g_autofree gchar *root = rehearsal_root(self);
	g_autofree gchar *agents_root = g_build_filename(self->state_dir, "agents",
	                                                 NULL);
	g_autofree gchar *logins_root = (self->config != NULL)
		? clawt_login_private_root(self->config, NULL) : NULL;
	g_autofree gchar *stores_root = clawt_agent_store_root(self->state_dir);
	g_autoptr(GDir) dir = g_dir_open(root, 0, NULL);
	const gchar *entry;

	while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL) {
		g_autoptr(JsonNode) report = NULL;
		g_autofree gchar *rdir = NULL;
		JsonObject *object;
		JsonArray *copies;
		guint i;

		if (!g_str_has_prefix(entry, "rh") || find(self, entry) != NULL)
			continue;

		report = read_report(self, entry);
		rdir = g_build_filename(root, entry, NULL);

		if (report == NULL)
			continue;

		object = json_node_get_object(report);
		copies = json_object_has_member(object, "copies")
			? json_object_get_array_member(object, "copies") : NULL;

		for (i = 0; copies != NULL && i < json_array_get_length(copies); i++) {
			JsonObject *copy = json_array_get_object_element(copies, i);
			const gchar *copy_id = json_object_get_string_member_with_default(
				copy, "copy", NULL);
			const gchar *live = json_object_get_string_member_with_default(
				copy, "agent", NULL);

			if (copy_id != NULL && clawt_is_valid_id(copy_id) &&
			    g_str_has_prefix(copy_id, entry)) {
				g_autofree gchar *state = g_build_filename(agents_root, copy_id,
				                                           NULL);
				g_autofree gchar *store = clawt_agent_store_dir(
					self->state_dir, copy_id);
				g_autoptr(GError) unkept = NULL;

				/* It was paid for, as one that ended is (#1023). */
				if (!clawt_usage_spent_keep(self->state_dir, copy_id, state,
				                            &unkept))
					g_warning("rehearsal: what %s spent is not in the "
					          "totals any more: %s", copy_id,
					          unkept->message);
				clawt_remove_tree(state, agents_root, NULL);
				clawt_remove_tree(store, stores_root, NULL);
				{
					g_autofree gchar *launch = clawt_agent_launch_dir(state);
					g_autofree gchar *launch_root =
						g_path_get_dirname(launch);

					clawt_remove_tree(launch, launch_root, NULL);
				}
				if (logins_root != NULL) {
					g_autofree gchar *login = g_build_filename(logins_root,
					                                           copy_id, NULL);

					clawt_remove_tree(login, logins_root, NULL);
				}
			}
			if (live != NULL && clawt_is_valid_id(live)) {
				g_autofree gchar *workspace = g_build_filename(rdir, live, NULL);

				clawt_remove_tree(workspace, rdir, NULL);
			}
		}

		if (g_strcmp0(json_object_get_string_member_with_default(object,
		                                                         "state", ""),
		              "running") == 0 ||
		    g_strcmp0(json_object_get_string_member_with_default(object,
		                                                         "state", ""),
		              "preparing") == 0) {
			g_autofree gchar *path = g_build_filename(rdir, REHEARSAL_REPORT,
			                                          NULL);

			json_object_set_string_member(object, "state", "failed");
			json_object_set_string_member(object, "reason",
			                              "the daemon stopped while it ran");
			json_object_set_int_member(object, "finished_at",
			                           g_get_real_time() / G_USEC_PER_SEC);
			write_json(path, report, NULL);
		}
	}
}

/* Whether @task belongs to a rehearsal: from one, or to or from a copy. */
static gboolean
task_is_rehearsal(ClawtDaemon *self, ClawtTask *task)
{
	return task != NULL &&
	       (g_strcmp0(clawt_task_get_origin(task), REHEARSAL_SENDER) == 0 ||
	        clawt_daemon_rehearsal_of(self,
	                                  clawt_task_get_origin(task)) != NULL ||
	        clawt_daemon_rehearsal_of(self,
	                                  clawt_task_get_assignee(task)) != NULL);
}

/*
 * The VENTURE mirror's question (security review of #148): a rehearsal's
 * task queues nothing.  Neither its copy nor REHEARSAL_SENDER has a
 * VENTURE account, so the mirror would have filed it as the operator's
 * service account -- a live ticket for work that never happened.  Asked
 * while the copies exist, at the save that would queue the row.
 */
static gboolean
hook_mirror_skips(const gchar *task_id, gpointer user_data)
{
	ClawtDaemon *self = user_data;

	return self->tasks != NULL &&
	       task_is_rehearsal(self, clawt_task_manager_get(self->tasks,
	                                                      task_id));
}

/*
 * The router's fence (fix-check of #148): every message any door of the
 * daemon sends goes through clawt_mailbox_router_send(), and this is
 * asked there for each recipient.  The doors that compose a message on
 * an agent's behalf -- the question to the party a task waits on, an
 * answer handed back up a chain, a settle notice, a review notice --
 * each named their recipient from the task or the room, and a copy that
 * named a live agent reached it.  One test here holds for all of them,
 * and for any door added later:
 *
 *  - a live agent is never handed a copy's message, nor one about a
 *    rehearsal's task, whoever composed it;
 *  - a copy is never handed a live agent's message, nor another
 *    rehearsal's copy's.
 *
 * The operator, the daemon's own sender and the rehearsal itself may
 * still write to a copy: that is how its work is handed over and how
 * it is told its task settled.
 */
static gchar *
hook_fence(ClawtMailboxRouter *router, const gchar *sender,
           const gchar *recipient, const gchar *task_id, gpointer user_data)
{
	ClawtDaemon *self = user_data;
	const gchar *theirs = clawt_daemon_rehearsal_of(self, sender);
	const gchar *ours = clawt_daemon_rehearsal_of(self, recipient);
	ClawtTask *task = (task_id != NULL && self->tasks != NULL)
		? clawt_task_manager_get(self->tasks, task_id) : NULL;

	(void)router;

	if (ours == NULL) {
		if (theirs != NULL)
			return g_strdup_printf(
				"%s is a rehearsal's throwaway copy; nothing it sends "
				"reaches %s, an agent of the live fleet.", sender,
				recipient);

		if (task_is_rehearsal(self, task))
			return g_strdup_printf(
				"task %s is a rehearsal's; %s, an agent of the live "
				"fleet, is told nothing about it.", task_id, recipient);

		return NULL;
	}

	if (theirs != NULL && g_strcmp0(theirs, ours) != 0)
		return g_strdup_printf("%s is another rehearsal's copy.", sender);

	if (theirs == NULL && sender != NULL && self->agents != NULL &&
	    clawt_agent_manager_get(self->agents, sender) != NULL)
		return g_strdup_printf(
			"%s is a rehearsal's throwaway copy; %s, an agent of the live "
			"fleet, cannot write to it.", recipient, sender);

	return NULL;
}

/*
 * The room fence (security review of #148, round 3): a copy's post is
 * never recorded in a room a live agent is a member of.  The operator
 * can still make such a room -- by any door, the file included -- and
 * the copy is not refused membership; what it says there is refused
 * instead, whole, because the per-recipient fence only kept it out of
 * live *mailboxes*: the room's history still held it, every live member
 * read it in its catch-up, and the room outlives the rehearsal.  One
 * test at the router covers every door a post can come through.  The
 * operator is not a live agent here: `user` reading a copy is what a
 * rehearsal is for.
 */
static gchar *
hook_room_fence(ClawtMailboxRouter *router, const gchar *sender,
                ClawtRoom *room, gpointer user_data)
{
	ClawtDaemon *self = user_data;
	GPtrArray *members;
	guint i;

	(void)router;

	if (clawt_daemon_rehearsal_of(self, sender) == NULL || room == NULL ||
	    self->agents == NULL)
		return NULL;

	members = clawt_room_get_members(room);
	for (i = 0; members != NULL && i < members->len; i++) {
		const gchar *member = g_ptr_array_index(members, i);

		if (g_strcmp0(member, sender) == 0 ||
		    clawt_daemon_rehearsal_of(self, member) != NULL)
			continue;

		if (clawt_agent_manager_get(self->agents, member) != NULL)
			return g_strdup_printf(
				"%s is a rehearsal's throwaway copy, and %s has %s, an "
				"agent of the live fleet, in it: nothing the copy says is "
				"recorded there.", sender, clawt_room_get_id(room), member);
	}

	return NULL;
}

static void
stamp_event(ClawtEvent *event, gpointer user_data)
{
	ClawtDaemon *self = user_data;

	if (clawt_daemon_rehearsal_quarantines(self, event))
		clawt_event_set_detail(event, "rehearsal", "true");
}

void
clawt_daemon_rehearsal_setup(ClawtDaemon *self)
{
	ClawtMcpRehearsalHooks hooks = { 0 };

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->rehearsals == NULL)
		self->rehearsals = g_hash_table_new_full(
			g_str_hash, g_str_equal, NULL, (GDestroyNotify)rehearsal_free);

	hooks.of_agent = hook_of_agent;
	hooks.record = hook_record;
	hooks.resolve = hook_resolve;
	hooks.rehearse = hook_rehearse;
	hooks.wants_copy = hook_wants_copy;
	hooks.make_copies = hook_make_copies;
	hooks.rehearse_async = hook_rehearse_async;

	if (self->mcp_tools != NULL)
		clawt_mcp_tools_set_rehearsal_hooks(self->mcp_tools, &hooks, self,
		                                    NULL);

	if (self->bus != NULL)
		clawt_event_bus_set_stamp_func(self->bus, stamp_event, self);

	if (self->task_store != NULL)
		clawt_task_store_set_mirror_skip_func(self->task_store,
		                                      hook_mirror_skips, self, NULL);

	if (self->router != NULL) {
		clawt_mailbox_router_set_fence_func(self->router, hook_fence, self);
		clawt_mailbox_router_set_room_fence_func(self->router,
		                                         hook_room_fence, self);
	}

	if (self->state_dir != NULL) {
		sweep(self);
		prune(self);
		self->rehearsal_prune_id = attach_on(
			self, g_timeout_source_new_seconds(REHEARSAL_PRUNE_SECONDS),
			prune_tick, self, NULL);
	}
}

void
clawt_daemon_rehearsal_readd(ClawtDaemon *self, ClawtConfig *previous)
{
	GPtrArray *agents;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (previous == NULL || self->config == NULL)
		return;

	/* A running rehearsal's copies, carried across as they stand. */
	agents = clawt_config_get_agents(previous);
	for (i = 0; agents != NULL && i < agents->len; i++) {
		ClawtAgentConfig *agent = g_ptr_array_index(agents, i);

		if (clawt_agent_config_get_rehearsal_id(agent) != NULL)
			clawt_config_adopt_scratch_agent(self->config, agent);
	}
}

void
clawt_daemon_rehearsal_teardown(ClawtDaemon *self)
{
	g_autoptr(GList) values = NULL;
	GList *l;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->rehearsal_prune_id != 0) {
		remove_source(self, self->rehearsal_prune_id);
		self->rehearsal_prune_id = 0;
	}

	if (self->mcp_tools != NULL)
		clawt_mcp_tools_set_rehearsal_hooks(self->mcp_tools, NULL, NULL, NULL);

	if (self->rehearsals == NULL) {
		if (self->bus != NULL)
			clawt_event_bus_set_stamp_func(self->bus, NULL, NULL);
		if (self->task_store != NULL)
			clawt_task_store_set_mirror_skip_func(self->task_store, NULL,
			                                      NULL, NULL);
		if (self->router != NULL) {
			clawt_mailbox_router_set_fence_func(self->router, NULL, NULL);
			clawt_mailbox_router_set_room_fence_func(self->router, NULL,
			                                         NULL);
		}
		return;
	}

	/* Reports already on their way are written first: they read copies. */
	diffs_wait(self);

	/*
	 * Every running one ends with the daemon, its report written; and
	 * every copy goes now, not on an idle that will never run.
	 */
	values = g_hash_table_get_values(self->rehearsals);
	for (l = values; l != NULL; l = l->next) {
		Rehearsal *r = l->data;

		if (rehearsal_is_running(r))
			rehearsal_finish_full(self, r, "cancelled", "the daemon stopped",
			                      TRUE);

		g_hash_table_remove_all(r->pipes);
		while (r->copies->len > 0)
			copy_remove(self, r, g_ptr_array_index(r->copies, 0));
	}

	g_clear_pointer(&self->rehearsals, g_hash_table_unref);

	/* After the endings above, whose saves must still be skipped. */
	if (self->bus != NULL)
		clawt_event_bus_set_stamp_func(self->bus, NULL, NULL);
	if (self->task_store != NULL)
		clawt_task_store_set_mirror_skip_func(self->task_store, NULL, NULL,
		                                      NULL);
	if (self->router != NULL) {
		clawt_mailbox_router_set_fence_func(self->router, NULL, NULL);
		clawt_mailbox_router_set_room_fence_func(self->router, NULL, NULL);
	}
}

typedef struct {
	ClawtDaemon *daemon;
	gchar       *task_id;
} ReviewAccept;

/* A contained review, accepted once the signal that asked has returned. */
static gboolean
review_accept_idle(gpointer data)
{
	ReviewAccept *accept = data;
	ClawtTask *task = (accept->daemon->tasks != NULL)
		? clawt_task_manager_get(accept->daemon->tasks, accept->task_id)
		: NULL;

	if (task != NULL && clawt_task_get_state(task) == CLAWT_TASK_REVIEW &&
	    g_strcmp0(clawt_task_get_reviewer(task), REHEARSAL_SENDER) == 0) {
		g_autoptr(GError) error = NULL;
		g_autofree gchar *said = clawt_daemon_tasks_review(
			accept->daemon, REHEARSAL_SENDER, accept->task_id, TRUE,
			"accepted inside the rehearsal: its reviewer was outside it",
			&error);

		if (said == NULL)
			g_message("rehearsal: task %s could not be accepted: %s",
			          accept->task_id,
			          error != NULL ? error->message : "?");
	}

	return G_SOURCE_REMOVE;
}

static void
review_accept_free(gpointer data)
{
	ReviewAccept *accept = data;

	g_object_unref(accept->daemon);
	g_free(accept->task_id);
	g_free(accept);
}

gboolean
clawt_daemon_rehearsal_contain_review(ClawtDaemon *self, ClawtTask *task)
{
	const gchar *ours;
	const gchar *theirs;
	const gchar *reviewer;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (task == NULL || clawt_task_get_reviewer(task) == NULL)
		return FALSE;

	reviewer = clawt_task_get_reviewer(task);
	ours = clawt_daemon_rehearsal_of(self, clawt_task_get_assignee(task));
	theirs = clawt_daemon_rehearsal_of(self, reviewer);

	if (g_strcmp0(ours, theirs) == 0 ||
	    g_strcmp0(reviewer, REHEARSAL_SENDER) == 0)
		return FALSE;

	if (ours != NULL) {
		ReviewAccept *accept = g_new0(ReviewAccept, 1);
		g_autofree gchar *label = g_strdup_printf(
			"asked %s to review task %s, outside the rehearsal",
			g_strcmp0(reviewer, "user") == 0 ? "the operator" : reviewer,
			clawt_task_get_id(task));

		/*
		 * A copy's work, a reviewer outside: contained, recorded, and
		 * accepted by the rehearsal itself so the work still settles.
		 */
		clawt_daemon_rehearsal_note_call(self, clawt_task_get_assignee(task),
		                                 clawt_task_get_room(task), "review",
		                                 CLAWT_REHEARSAL_CONTAINED, label,
		                                 NULL);
		clawt_task_set_reviewer(task, REHEARSAL_SENDER);

		accept->daemon = g_object_ref(self);
		accept->task_id = g_strdup(clawt_task_get_id(task));
		attach_on(self, g_idle_source_new(), review_accept_idle, accept,
		          review_accept_free);
		return TRUE;
	}

	/*
	 * Live work, a copy as its reviewer: refused where it is set, so
	 * this is a reviewer that outlived its check.  The operator reviews
	 * it instead, never the copy.
	 */
	clawt_task_set_reviewer(task, "user");
	return FALSE;
}

gboolean
clawt_daemon_rehearsal_quarantines(ClawtDaemon *self, ClawtEvent *event)
{
	const gchar *subject;
	ClawtTask *task;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (event == NULL)
		return FALSE;

	if (g_str_has_prefix(clawt_event_get_kind(event), "rehearsal."))
		return TRUE;

	subject = clawt_event_get_subject(event);
	if (clawt_daemon_rehearsal_of(self, subject) != NULL)
		return TRUE;

	if (clawt_daemon_rehearsal_of(self,
	                              clawt_event_get_detail(event, "agent")) != NULL)
		return TRUE;

	/*
	 * A message (security review of #148): its subject is the room and
	 * its sender is `from`, so neither test above sees a copy in it.
	 * From a copy or from the rehearsal itself, into a room a copy is
	 * in, or about a rehearsal's task: the body is the rehearsal's, and
	 * no plugin, automation, linked fleet or Grok bot reads it.
	 */
	if (clawt_daemon_rehearsal_of(self,
	                              clawt_event_get_detail(event, "from")) != NULL ||
	    g_strcmp0(clawt_event_get_detail(event, "from"),
	              REHEARSAL_SENDER) == 0)
		return TRUE;

	if (subject != NULL && self->rooms != NULL) {
		ClawtRoom *room = clawt_room_manager_get(self->rooms, subject);
		GPtrArray *members = (room != NULL) ? clawt_room_get_members(room)
		                                    : NULL;
		guint i;

		for (i = 0; members != NULL && i < members->len; i++)
			if (clawt_daemon_rehearsal_of(self,
			                              g_ptr_array_index(members, i)) != NULL)
				return TRUE;
	}

	if (self->tasks != NULL && clawt_event_get_detail(event, "task") != NULL &&
	    task_is_rehearsal(self, clawt_task_manager_get(
	        self->tasks, clawt_event_get_detail(event, "task"))))
		return TRUE;

	task = (subject != NULL && self->tasks != NULL)
		? clawt_task_manager_get(self->tasks, subject) : NULL;

	return task_is_rehearsal(self, task);
}
