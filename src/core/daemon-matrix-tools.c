/*
 * daemon-matrix-tools.c - Matrix tools for agents, through their link
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #735, the clawtilla half of libreclaw 0.44.0's Matrix tools
 * (libreclaw docs/bridge.org, "Matrix tools").  An agent whose Matrix
 * integration is on the matrix-glib channel can send, list its rooms,
 * read a room back, download and upload files and react, on its own
 * account, when it is asked -- not only answer the message that started
 * its turn.
 *
 * The agent's own libreclaw does the work, because it holds the account,
 * the store and the crypto keys: a client on the daemon would be another
 * device with none of them, reading nothing in an encrypted room.  So a
 * clawtilla_matrix_* call goes daemon -> agent as matrix.tool over the
 * link, exactly as matrix.verify does, and the agent answers once with
 * matrix.tool_result echoing the envelope id.
 *
 * What is allowed is decided here, before anything is sent:
 *
 *   - the gate: the integration is on matrix-glib, its tools_enabled is
 *     on (per agent through per_agent), and the agent's hello listed
 *     "matrix_tools".  The same predicate offers the tools and refuses a
 *     call, so a toggle turned off refuses at once;
 *   - the targets: the integration's `rooms` and its `tools_targets`,
 *     compared as written, and every user id in the Matrix channel's
 *     `accept_invites_from` -- the people the agent already joins on an
 *     invite, the operator among them -- named as that user id, which
 *     libreclaw resolves to the direct chat with them.  A room id is
 *     never allowed by that rule: the daemon cannot tell which room is
 *     whose direct chat without asking the homeserver as the agent;
 *   - the files: `root` is the agent's own workspace, from the config,
 *     never from the agent; a path that leaves it lexically is refused
 *     here, and libreclaw resolves every link against the same root;
 *   - a rehearsal copy never reaches Matrix: its calls are offered as
 *     the live agent's would be, then stubbed (send, upload, react) or
 *     contained (the reads) and recorded by the rehearsal, and refused
 *     here should one get this far.
 *
 * Every send, upload and reaction that went out is published as
 * matrix.sent -- agent, action, room, event id, size -- which the event
 * log keeps.  Nothing in it comes from a credential.
 *
 * Nothing waits on the main loop: a call is answered late, from the
 * link's answer, a timeout, the link closing or the daemon stopping,
 * exactly once.
 */

#include "clawtilla.h"
#include "core/daemon-matrix-tools.h"
#include "core/daemon-call.h"

#include <string.h>

struct _ClawtMatrixTools {
	GHashTable *requests;     /* envelope id (owned by the request) -> */
	guint64     serial;
	guint       timeout_ms;
};

typedef struct {
	ClawtDaemon        *daemon;
	gchar              *envelope_id;
	gchar              *agent_id;
	gchar              *action;
	gchar              *room;          /* as asked, for the record */
	gint64              size;          /* what went out, for the record */
	GSource            *timeout;
	ClawtMcpMediaReply  reply;
	gpointer            reply_data;
} ToolRequest;

static void
tool_request_free(gpointer data)
{
	ToolRequest *request = data;

	if (request->timeout != NULL) {
		g_source_destroy(request->timeout);
		g_source_unref(request->timeout);
	}
	g_free(request->envelope_id);
	g_free(request->agent_id);
	g_free(request->action);
	g_free(request->room);
	g_free(request);
}

/* Answers @request's caller, once; the request is the caller's to free. */
static void
answer(ToolRequest *request, const gchar *text, gboolean is_error)
{
	ClawtMcpMediaReply reply = request->reply;

	request->reply = NULL;
	if (reply != NULL)
		reply(text, NULL, is_error, request->reply_data);
}

/* ── The gate ────────────────────────────────────────────────────── */

/*
 * The live agent a rehearsal copy stands for, or @agent_id itself.  A
 * copy's integrations are dropped, so judging it as itself would refuse
 * a call the rehearsal should stub -- and the rehearsal's record of what
 * the copy tried would miss it.
 */
static const gchar *
live_agent_of(ClawtDaemon *self, const gchar *agent_id)
{
	const gchar *live = clawt_daemon_rehearsal_live_of(self, agent_id);

	return (live != NULL) ? live : agent_id;
}

/*
 * The Matrix binding @agent_id's tools would use, in @bindings (which
 * the caller frees), or NULL with @why set.
 */
static ClawtIntegrationBinding *
matrix_binding(ClawtDaemon  *self,
               ClawtAgent   *agent,
               GPtrArray   **bindings,
               gchar       **why)
{
	ClawtIntegrationBinding *binding;

	*bindings = clawt_integration_resolve_for_agent(self->config,
		clawt_agent_get_config(agent));
	binding = clawt_integration_find_binding(*bindings, "matrix");

	if (binding == NULL) {
		*why = g_strdup("You have no Matrix integration.");
		return NULL;
	}

	if (!clawt_integration_matrix_wants_glib(binding)) {
		*why = g_strdup("Your Matrix integration is on the libsoup "
		                "channel; the Matrix tools need backend: "
		                "matrix-glib.");
		return NULL;
	}

	if (!clawt_integration_binding_get_boolean(binding, "tools_enabled")) {
		*why = g_strdup("The Matrix tools are turned off for you "
		                "(tools_enabled: false on your Matrix "
		                "integration).");
		return NULL;
	}

	return binding;
}

gboolean
clawt_daemon_matrix_tools_available(ClawtDaemon  *self,
                                    const gchar  *agent_id,
                                    gchar       **why)
{
	g_autoptr(GPtrArray) bindings = NULL;
	g_autofree gchar *reason = NULL;
	ClawtAgent *agent;
	ClawtLink *link;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (why != NULL)
		*why = NULL;

	agent = (self->agents != NULL && agent_id != NULL)
		? clawt_agent_manager_get(self->agents,
		                          live_agent_of(self, agent_id))
		: NULL;

	if (agent == NULL || self->config == NULL) {
		if (why != NULL)
			*why = g_strdup("There is no such agent.");
		return FALSE;
	}

	if (matrix_binding(self, agent, &bindings, &reason) == NULL) {
		if (why != NULL)
			*why = g_steal_pointer(&reason);
		return FALSE;
	}

	/*
	 * Only an agent that said it answers matrix.tool is ever sent one:
	 * an older libreclaw, or one built without MATRIX_GLIB=1, would
	 * never answer.
	 */
	link = clawt_agent_get_link(agent);

	if (link == NULL || !clawt_link_is_open(link)) {
		if (why != NULL)
			*why = g_strdup("Your Matrix tools are not reachable: your "
			                "link to the daemon is down.");
		return FALSE;
	}

	if (!clawt_link_get_can_matrix_tools(link)) {
		if (why != NULL)
			*why = g_strdup("Your libreclaw has no Matrix tools: they "
			                "need libreclaw 0.44.0 or newer built with "
			                "MATRIX_GLIB=1, on the matrix-glib channel.");
		return FALSE;
	}

	return TRUE;
}

/* ── The targets ─────────────────────────────────────────────────── */

/*
 * Whether @target is a user id listed in the agent's Matrix channel's
 * `accept_invites_from` (VENTURE #735).  That list is the people the
 * agent joins on an invite -- the operator, usually -- so a direct chat
 * with one of them is a target without a second list naming them again.
 * No new key: the list is `channels.matrix.accept_invites_from` in the
 * agent's `libreclaw:` passthrough, whose keys libreclaw merges into the
 * channel block the integration renders, so it is the integration's
 * channel's list either way.
 *
 * Only a user id entry counts, compared byte for byte the way libreclaw
 * compares it: a bare server name lets the agent *join* anyone on that
 * server's invite, which is not the same as letting it write to them.
 * And only @target spelled as that user id: libreclaw resolves it to the
 * existing direct chat, but a room id that happens to be that chat is
 * not recognisable here without asking the homeserver as the agent.
 */
static gboolean
target_is_invite_user(ClawtAgent *agent, const gchar *target)
{
	g_auto(GStrv) listed = NULL;
	guint i;

	if (agent == NULL || target == NULL || target[0] != '@')
		return FALSE;

	listed = clawt_agent_config_get_string_list(
		clawt_agent_get_config(agent),
		"libreclaw.channels.matrix.accept_invites_from");

	for (i = 0; listed != NULL && listed[i] != NULL; i++) {
		const gchar *entry = g_strstrip(listed[i]);

		if (entry[0] == '@' && strcmp(entry, target) == 0)
			return TRUE;
	}

	return FALSE;
}

/*
 * Whether @target may be reached: it is in the integration's `rooms` or
 * its `tools_targets`, as written, or it is the user id of somebody the
 * agent accepts invites from (target_is_invite_user()).  Compared as
 * written, because the daemon cannot resolve an alias or a user's direct
 * chat without asking the homeserver -- and asking would be the agent's
 * account doing it.
 */
static gboolean
target_allowed(ClawtAgent *agent, ClawtIntegrationBinding *binding,
               const gchar *target)
{
	static const gchar *const keys[] = { "rooms", "tools_targets", NULL };
	guint k;

	for (k = 0; keys[k] != NULL; k++) {
		g_auto(GStrv) listed =
			clawt_integration_binding_get_string_list(binding, keys[k]);
		guint i;

		for (i = 0; listed != NULL && listed[i] != NULL; i++)
			if (g_strcmp0(g_strstrip(listed[i]), target) == 0)
				return TRUE;
	}

	return target_is_invite_user(agent, target);
}

/* ── The request ─────────────────────────────────────────────────── */

/* The members each action carries, besides `action` and `root`. */
static const gchar *const STRING_MEMBERS[] = {
	"room", "body", "format", "reply_to", "thread_root", "mxc",
	"event_id", "path", "caption", "name", "key", NULL
};
static const gchar *const BOOLEAN_MEMBERS[] = {
	"create_dm", "overwrite", NULL
};
static const gchar *const INTEGER_MEMBERS[] = {
	"limit", "since", "max_bytes", NULL
};

static const gchar *const ACTIONS[] = {
	"send", "rooms", "history", "media_download", "media_upload", "react",
	NULL
};

/*
 * Copies one argument into @payload as its wire type.  A member of the
 * wrong type is copied as it is and libreclaw answers `invalid`, which
 * is a better refusal than one made up here.
 */
static void
copy_member(JsonObject *payload, JsonObject *arguments, const gchar *name)
{
	if (arguments == NULL || !json_object_has_member(arguments, name))
		return;

	json_object_set_member(payload, name,
		json_node_copy(json_object_get_member(arguments, name)));
}

/*
 * The mentions argument: a comma-separated string (the tool schema has
 * no arrays) or an array, onto the wire's array of user ids.
 */
static void
copy_mentions(JsonObject *payload, JsonObject *arguments)
{
	JsonNode *node;
	JsonArray *array;

	if (arguments == NULL || !json_object_has_member(arguments, "mentions"))
		return;

	node = json_object_get_member(arguments, "mentions");

	if (JSON_NODE_HOLDS_ARRAY(node)) {
		json_object_set_member(payload, "mentions", json_node_copy(node));
		return;
	}

	if (JSON_NODE_HOLDS_VALUE(node) &&
	    json_node_get_value_type(node) == G_TYPE_STRING) {
		g_auto(GStrv) parts = g_strsplit(json_node_get_string(node), ",", -1);
		guint i;

		array = json_array_new();
		for (i = 0; parts[i] != NULL; i++) {
			const gchar *user = g_strstrip(parts[i]);

			if (*user != '\0')
				json_array_add_string_element(array, user);
		}
		json_object_set_array_member(payload, "mentions", array);
		return;
	}

	json_object_set_member(payload, "mentions", json_node_copy(node));
}

/*
 * Whether @path stays under @root, lexically: `..` and an absolute path
 * outside it are refused here, before anything is sent.  Links are
 * libreclaw's to resolve, against the same root, when it opens the file;
 * resolving them here would be file-system work on the daemon's loop.
 * Answers the absolute path to send, or NULL.
 */
static gchar *
path_under_root(const gchar *root, const gchar *path)
{
	g_autofree gchar *canonical = NULL;
	gsize length = strlen(root);

	canonical = g_canonicalize_filename(path != NULL ? path : ".", root);

	if (g_strcmp0(canonical, root) == 0)
		return g_steal_pointer(&canonical);

	if (strncmp(canonical, root, length) != 0 ||
	    (root[length - 1] != '/' && canonical[length] != '/'))
		return NULL;

	return g_steal_pointer(&canonical);
}

/*
 * The text the model reads for an answer: the agent's members, as JSON,
 * with a hint for the refusals an agent can do something about.
 */
static gchar *
answer_text(const gchar *action, JsonObject *payload, gboolean *is_error)
{
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar *json = NULL;
	const gchar *reason;
	const gchar *error;
	const gchar *hint = NULL;

	*is_error = !json_object_get_boolean_member_with_default(payload, "ok",
	                                                         FALSE);

	if (!*is_error) {
		json_node_set_object(root, payload);
		json_generator_set_root(generator, root);
		json_generator_set_pretty(generator, TRUE);
		json = json_generator_to_data(generator, NULL);

		return g_steal_pointer(&json);
	}

	reason = json_object_get_string_member_with_default(payload, "reason",
	                                                    "failed");
	error = json_object_get_string_member_with_default(payload, "error", "");

	if (g_strcmp0(reason, "no_dm") == 0)
		hint = " There is no direct chat with them yet: pass create_dm "
		       "true to make one.";
	else if (g_strcmp0(reason, "not_connected") == 0)
		hint = " The Matrix channel is still connecting; try again "
		       "shortly.";
	else if (g_strcmp0(reason, "exists") == 0)
		hint = " Pass overwrite true to replace it, or another path.";
	else if (g_strcmp0(reason, "path_refused") == 0)
		hint = " Only files inside your workspace can be read or written.";
	else if (g_strcmp0(reason, "too_large") == 0)
		hint = " Nothing was written or sent.";

	return g_strdup_printf("Matrix %s was refused (%s): %s%s", action,
	                       reason, error, hint != NULL ? hint : "");
}

/* What went out, for matrix.sent: the bytes of the words or the file. */
static gint64
sent_size(const gchar *action, JsonObject *arguments, JsonObject *payload)
{
	if (g_strcmp0(action, "media_upload") == 0)
		return json_object_get_int_member_with_default(payload, "size", 0);

	if (g_strcmp0(action, "send") == 0 && arguments != NULL) {
		const gchar *body = json_object_get_string_member_with_default(
			arguments, "body", NULL);

		return (body != NULL) ? (gint64)strlen(body) : 0;
	}

	if (g_strcmp0(action, "react") == 0)
		return (gint64)strlen(json_object_get_string_member_with_default(
			payload, "key", ""));

	return 0;
}

static gboolean
is_outward(const gchar *action)
{
	return g_strcmp0(action, "send") == 0 ||
	       g_strcmp0(action, "media_upload") == 0 ||
	       g_strcmp0(action, "react") == 0;
}

/* Publishes one send, upload or reaction that went out. */
static void
record_sent(ClawtDaemon *self, ToolRequest *request, JsonObject *payload)
{
	g_autoptr(ClawtEvent) event = NULL;
	g_autofree gchar *size = NULL;

	if (self->bus == NULL || !is_outward(request->action))
		return;

	size = g_strdup_printf("%" G_GINT64_FORMAT, request->size);
	event = clawt_event_new(CLAWT_MATRIX_TOOLS_EVENT, request->agent_id);
	clawt_event_set_detail(event, "action", request->action);
	clawt_event_set_detail(event, "room",
		json_object_get_string_member_with_default(payload, "room_id",
		                                           request->room));
	clawt_event_set_detail(event, "event_id",
		json_object_get_string_member_with_default(payload, "event_id",
		                                           ""));
	clawt_event_set_detail(event, "size", size);
	clawt_event_set_detail(event, "encrypted",
		json_object_get_boolean_member_with_default(payload, "encrypted",
		                                            FALSE)
		? "true" : "false");
	clawt_event_bus_publish(self->bus, event);
}

static gboolean
on_request_timeout(gpointer data)
{
	ToolRequest *request = data;
	ClawtDaemon *self = request->daemon;
	struct _ClawtMatrixTools *state = self->matrix_tools;
	g_autofree gchar *text = NULL;

	g_source_unref(request->timeout);
	request->timeout = NULL;

	if (state == NULL ||
	    !g_hash_table_steal(state->requests, request->envelope_id))
		return G_SOURCE_REMOVE;

	text = g_strdup_printf("Your libreclaw did not answer the Matrix %s "
	                       "within %u seconds. It may still have happened: "
	                       "check with clawtilla_matrix_history before "
	                       "trying again.",
	                       request->action, state->timeout_ms / 1000);
	answer(request, text, TRUE);
	tool_request_free(request);

	return G_SOURCE_REMOVE;
}

/* clawtilla_matrix_* -> the agent, through the MCP tools' hook. */
static void
matrix_call(const gchar        *agent_id,
            const gchar        *tool,
            JsonObject         *arguments,
            ClawtMcpMediaReply  reply,
            gpointer            reply_data,
            gpointer            user_data)
{
	ClawtDaemon *self = CLAWT_DAEMON(user_data);
	struct _ClawtMatrixTools *state = self->matrix_tools;
	g_autoptr(GPtrArray) bindings = NULL;
	g_autoptr(JsonObject) payload = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *why = NULL;
	ClawtIntegrationBinding *binding;
	ClawtAgent *agent;
	ClawtLink *link;
	ToolRequest *request;
	const gchar *action;
	const gchar *room;
	guint i;

	request = g_new0(ToolRequest, 1);
	request->daemon = self;
	request->agent_id = g_strdup(agent_id);
	request->reply = reply;
	request->reply_data = reply_data;

	action = (tool != NULL && g_str_has_prefix(tool, CLAWT_MATRIX_TOOLS_PREFIX))
		? tool + strlen(CLAWT_MATRIX_TOOLS_PREFIX) : "";
	request->action = g_strdup(action);

	if (state == NULL || !g_strv_contains(ACTIONS, action)) {
		answer(request, "That is not a Matrix tool this daemon has.", TRUE);
		tool_request_free(request);
		return;
	}

	/*
	 * A rehearsal stubs or contains these before they get here.  One
	 * that did not would be a copy reaching real people.
	 */
	if (clawt_daemon_rehearsal_of(self, agent_id) != NULL) {
		answer(request, "A rehearsal copy never reaches Matrix; the call "
		       "was not made.", TRUE);
		tool_request_free(request);
		return;
	}

	/* The gate again: a toggle turned off since the list was read. */
	if (!clawt_daemon_matrix_tools_available(self, agent_id, &why)) {
		answer(request, why, TRUE);
		tool_request_free(request);
		return;
	}

	agent = clawt_agent_manager_get(self->agents, agent_id);
	binding = matrix_binding(self, agent, &bindings, &why);
	link = clawt_agent_get_link(agent);

	if (binding == NULL || link == NULL) {
		answer(request, why != NULL ? why : "You have no Matrix tools.",
		       TRUE);
		tool_request_free(request);
		return;
	}

	payload = json_object_new();
	json_object_set_string_member(payload, "action", action);

	for (i = 0; STRING_MEMBERS[i] != NULL; i++)
		copy_member(payload, arguments, STRING_MEMBERS[i]);
	for (i = 0; BOOLEAN_MEMBERS[i] != NULL; i++)
		copy_member(payload, arguments, BOOLEAN_MEMBERS[i]);
	for (i = 0; INTEGER_MEMBERS[i] != NULL; i++)
		copy_member(payload, arguments, INTEGER_MEMBERS[i]);
	copy_mentions(payload, arguments);

	/* rooms takes nothing; a member it was given is no business of it. */
	if (g_strcmp0(action, "rooms") == 0) {
		json_object_unref(payload);
		payload = json_object_new();
		json_object_set_string_member(payload, "action", action);
	}

	/*
	 * Every room named is checked, whichever action names it: reading a
	 * room is as much the integration's business as writing to it.
	 */
	room = json_object_get_string_member_with_default(payload, "room", NULL);
	request->room = g_strdup(room);

	/* A room that is not a string is never sent: it was not checked. */
	if (room == NULL && json_object_has_member(payload, "room")) {
		answer(request, "`room` must be a room id, an alias or a user id, "
		       "as a string.", TRUE);
		tool_request_free(request);
		return;
	}

	if (room != NULL && !target_allowed(agent, binding, room)) {
		g_autofree gchar *text = g_strdup_printf(
			"%s is not one of the rooms or people your Matrix tools may "
			"reach: only the integration's rooms, its tools_targets and "
			"the user ids in your Matrix channel's accept_invites_from "
			"are. A direct chat with one of those people is reached by "
			"their user id, not by the room's id. For anything else, ask "
			"the operator to add it to tools_targets.", room);

		answer(request, text, TRUE);
		tool_request_free(request);
		return;
	}

	/*
	 * Files: the root is the agent's own workspace, whatever the agent
	 * sent, and a path that leaves it is refused before anything goes.
	 */
	if (g_strcmp0(action, "media_download") == 0 ||
	    g_strcmp0(action, "media_upload") == 0) {
		g_autofree gchar *workspace = clawt_agent_config_get_workspace(
			clawt_agent_get_config(agent));
		g_autofree gchar *root = NULL;
		g_autofree gchar *path = NULL;
		const gchar *asked = json_object_get_string_member_with_default(
			payload, "path", NULL);

		if (asked == NULL && json_object_has_member(payload, "path")) {
			answer(request, "`path` must be a string.", TRUE);
			tool_request_free(request);
			return;
		}

		if (workspace == NULL || !g_path_is_absolute(workspace)) {
			answer(request, "You have no workspace for Matrix files to "
			       "go in or come from.", TRUE);
			tool_request_free(request);
			return;
		}

		root = g_canonicalize_filename(workspace, NULL);
		path = path_under_root(root, asked);

		if (path == NULL) {
			g_autofree gchar *text = g_strdup_printf(
				"%s is outside your workspace (%s); Matrix files are "
				"read from and written to your workspace only.",
				asked, root);

			answer(request, text, TRUE);
			tool_request_free(request);
			return;
		}

		json_object_set_string_member(payload, "root", root);
		if (asked != NULL)
			json_object_set_string_member(payload, "path", path);
	}

	request->envelope_id = g_strdup_printf("mxt-%" G_GUINT64_FORMAT,
	                                       ++state->serial);
	request->size = sent_size(action, arguments, payload);

	if (!clawt_link_matrix_tool(link, request->envelope_id, payload,
	                            &error)) {
		g_autofree gchar *text = g_strdup_printf(
			"The Matrix %s could not be sent to your libreclaw: %s",
			action, error->message);

		answer(request, text, TRUE);
		tool_request_free(request);
		return;
	}

	request->timeout = g_timeout_source_new(state->timeout_ms);
	g_source_set_callback(request->timeout, on_request_timeout, request,
	                      NULL);
	g_source_attach(request->timeout, self->main_context);
	g_hash_table_insert(state->requests, request->envelope_id, request);
}

static gboolean
matrix_available(const gchar *agent_id, gpointer user_data)
{
	return clawt_daemon_matrix_tools_available(CLAWT_DAEMON(user_data),
	                                           agent_id, NULL);
}

void
clawt_daemon_on_matrix_tool_result(ClawtLinkServer *server,
                                   const gchar     *agent_id,
                                   const gchar     *envelope_id,
                                   JsonObject      *payload,
                                   gpointer         user_data)
{
	ClawtDaemon *self = CLAWT_DAEMON(user_data);
	struct _ClawtMatrixTools *state = self->matrix_tools;
	ToolRequest *request;
	g_autofree gchar *text = NULL;
	gboolean is_error = TRUE;

	(void)server;

	if (state == NULL || envelope_id == NULL || payload == NULL)
		return;

	/* A call asked what was said before it (daemon-call-matrix.c). */
	if (g_str_has_prefix(envelope_id, CLAWT_CALL_SEED_PREFIX))
		return;

	request = g_hash_table_lookup(state->requests, envelope_id);

	/*
	 * Only the agent asked can answer: an envelope id is not a secret,
	 * and another agent echoing one must not settle a call it was not
	 * sent.  A late answer, after the timeout, finds nothing.
	 */
	if (request == NULL || g_strcmp0(request->agent_id, agent_id) != 0) {
		g_message("matrix tools: %s answered %s, which is not waiting on "
		          "it; ignored", agent_id != NULL ? agent_id : "(nobody)",
		          envelope_id);
		return;
	}

	g_hash_table_steal(state->requests, envelope_id);

	text = answer_text(request->action, payload, &is_error);
	if (!is_error)
		record_sent(self, request, payload);
	answer(request, text, is_error);
	tool_request_free(request);
}

/* Answers and frees every request @agent_id (or anybody, when NULL) has. */
static void
fail_requests(ClawtDaemon *self, const gchar *agent_id, const gchar *text)
{
	struct _ClawtMatrixTools *state = self->matrix_tools;
	g_autoptr(GPtrArray) failed = g_ptr_array_new();
	GHashTableIter iter;
	gpointer value;
	guint i;

	if (state == NULL)
		return;

	g_hash_table_iter_init(&iter, state->requests);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		ToolRequest *request = value;

		if (agent_id == NULL ||
		    g_strcmp0(request->agent_id, agent_id) == 0) {
			g_hash_table_iter_steal(&iter);
			g_ptr_array_add(failed, request);
		}
	}

	for (i = 0; i < failed->len; i++) {
		ToolRequest *request = g_ptr_array_index(failed, i);

		answer(request, text, TRUE);
		tool_request_free(request);
	}
}

void
clawt_daemon_matrix_tools_link_lost(ClawtDaemon *self, const gchar *agent_id)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (agent_id == NULL)
		return;

	fail_requests(self, agent_id,
	              "Your link to the daemon closed before your libreclaw "
	              "answered; the Matrix action may or may not have "
	              "happened. Check with clawtilla_matrix_history.");
}

void
clawt_daemon_matrix_tools_link_added(ClawtDaemon *self, const gchar *agent_id)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (agent_id == NULL || self->matrix_tools == NULL)
		return;

	/*
	 * TOOLS.org was written at start, before the hello said what the
	 * agent can do; an agent believes that file over tools/list.
	 */
	if (clawt_daemon_matrix_tools_available(self, agent_id, NULL))
		clawt_daemon_refresh_tool_list(self, agent_id);
}

void
clawt_daemon_matrix_tools_set_timeout_ms(ClawtDaemon *self,
                                         guint        milliseconds)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->matrix_tools != NULL)
		self->matrix_tools->timeout_ms = milliseconds;
}

void
clawt_daemon_matrix_tools_setup(ClawtDaemon *self)
{
	static const ClawtMcpMatrixHooks hooks = {
		matrix_available,
		matrix_call
	};
	struct _ClawtMatrixTools *state;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->matrix_tools != NULL)
		return;

	state = g_new0(struct _ClawtMatrixTools, 1);
	state->requests = g_hash_table_new(g_str_hash, g_str_equal);
	state->timeout_ms = CLAWT_MATRIX_TOOLS_TIMEOUT_SECONDS * 1000;
	self->matrix_tools = state;

	if (self->mcp_tools != NULL)
		clawt_mcp_tools_set_matrix_hooks(self->mcp_tools, &hooks, self,
		                                 NULL);
}

void
clawt_daemon_matrix_tools_teardown(ClawtDaemon *self)
{
	struct _ClawtMatrixTools *state;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->matrix_tools == NULL)
		return;

	/* The tools lose the hook before the state it calls into goes. */
	if (self->mcp_tools != NULL)
		clawt_mcp_tools_set_matrix_hooks(self->mcp_tools, NULL, NULL, NULL);

	fail_requests(self, NULL,
	              "The daemon stopped before your libreclaw answered; the "
	              "Matrix action may or may not have happened.");

	state = self->matrix_tools;
	self->matrix_tools = NULL;
	g_hash_table_destroy(state->requests);
	g_free(state);
}
