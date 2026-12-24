/*
 * daemon-condition.c - Facts a conditional check reads
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A conditional routine's tree is evaluated by the wait engine.  This
 * file is the daemon's half of that: a command runs on the routine's
 * own computer, and every other leaf asks this query for one fact.
 * Comparing the fact is the leaf's job, in clawt-condition-eval.c.
 *
 * Fleet-wide reads are not decided here.  The leaf calls
 * clawt_condition_may_read_fleet() (clawt_condition_context_may_fleet())
 * before it asks, and wildebuild's leaves call the same function.
 * Nothing in this file grants a fleet read.
 *
 * A worker thread calls these, and the config, the agents, their
 * computers and mailboxes, the decisions and the runner's records are
 * the main loop's: it edits them in place, and a reload frees what it
 * replaces.  So each is read by a read_*() function on the main loop,
 * through clawt_daemon_condition_on_main(), and what comes back is a
 * copy or a reference (#999).  Only the task store, which answers from
 * its own thread, and the event log, which reads files, are asked from
 * the worker.
 */

#include "clawtilla.h"

#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "clawt-http.h"
#include "clawt-net.h"
#include "net/clawt-egress-gate.h"
#include "wait/clawt-condition-private.h"

/*
 * How many tasks one check will page through, and how many events.
 * Past the cap the count is of what was read, and the leaf says so
 * only by being short of the truth.  Documented in docs/routines.org.
 */
#define CONDITION_TASK_CAP  (1000)
#define CONDITION_EVENT_CAP (500)

static const gchar *
field_string(
	JsonObject  *fields,
	const gchar *key
){
	JsonNode *node;

	if (fields == NULL || key == NULL || !json_object_has_member(fields, key))
		return NULL;

	node = json_object_get_member(fields, key);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	return json_node_get_string(node);
}

/* clawt_daemon_condition_on_main(), for a read whose answer is a fact. */
static JsonObject *
fact_on_main(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	const gchar            *agent_id,
	JsonObject             *fields,
	ClawtConditionRead      read,
	GError                **error
){
	return clawt_daemon_condition_on_main(
		self, agent_id, fields, clawt_condition_context_get_now(ctx), read,
		(GDestroyNotify)json_object_unref, ctx->cancellable, error);
}

/* On the main loop.  A copy of the agent's workspace path. */
static gpointer
read_workspace(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	ClawtAgentConfig *config = NULL;
	gchar *workspace;

	(void)fields;
	(void)now_us;

	if (self->config != NULL && agent_id != NULL)
		config = clawt_config_get_agent(self->config, agent_id);

	workspace = (config != NULL) ? clawt_agent_config_get_workspace(config)
	                             : NULL;

	if (workspace == NULL)
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "agent %s has no workspace",
		            agent_id != NULL ? agent_id : "(none)");

	return workspace;
}

/*
 * What running a command on an agent's computer needs, taken on the main
 * loop.  The computer is referenced: a restart after a config change
 * replaces the agent's own.
 */
typedef struct {
	ClawtComputer *computer;   /* nullable: the agent has none */
	gchar         *workspace;  /* nullable */
} ExecPlace;

static void
exec_place_free(
	ExecPlace *place
){
	g_clear_object(&place->computer);
	g_free(place->workspace);
	g_free(place);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ExecPlace, exec_place_free)

/* On the main loop.  No computer is an answer, not an error. */
static gpointer
read_exec_place(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	ExecPlace *place = g_new0(ExecPlace, 1);
	ClawtAgent *agent = NULL;
	ClawtComputer *computer = NULL;

	(void)error;

	if (self->agents != NULL && agent_id != NULL)
		agent = clawt_agent_manager_get(self->agents, agent_id);

	if (agent != NULL)
		computer = clawt_agent_get_computer(agent);

	if (computer != NULL)
		place->computer = g_object_ref(computer);

	place->workspace = read_workspace(self, agent_id, fields, now_us, NULL);

	return place;
}

/*
 * A command, script_file, crispy or git leaf is clawtilla_computer_exec
 * repeated by the scheduler.  Withheld, or no computer, is ERROR and
 * the computer is not asked.  Decided before anything is run, so the
 * timeout seam stays 0 and proves nothing was started.  No tool object
 * means the list cannot be applied, and the caller still runs.
 */
static gpointer
read_permitted_exec_place(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	g_autofree gchar *refusal = clawt_mcp_exec_refusal(self->mcp_tools,
	                                                   agent_id);

	if (refusal != NULL) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_PERMISSION_DENIED, refusal);
		return NULL;
	}

	return read_exec_place(self, agent_id, fields, now_us, error);
}

static ExecPlace *
exec_place(
	ClawtDaemon         *self,
	const gchar         *agent_id,
	ClawtConditionRead   read,
	GCancellable        *cancellable,
	GError             **error
){
	return clawt_daemon_condition_on_main(self, agent_id, NULL, 0, read,
	                                      (GDestroyNotify)exec_place_free,
	                                      cancellable, error);
}

/*
 * How long after the TERM at the timeout a command on a container or a
 * distrobox is sent KILL, and how much longer than that the daemon waits
 * for the computer to say so.  The crispy leaf uses the same two
 * numbers (clawt-condition-leaves.c).
 */
#define CONDITION_KILL_AFTER_SECONDS (2)
#define CONDITION_EXEC_SLACK_SECONDS (10)

/*
 * Test seam, default off.  See clawt_daemon_condition_url_test_allow_private().
 * The byte counter is what the cap test compares across two body sizes.
 */
static gboolean condition_url_allow_private = FALSE;
static guint64 condition_url_bytes_read = 0;
static guint condition_exec_last_timeout = 0;

void
clawt_daemon_condition_url_test_allow_private(
	gboolean allow
){
	condition_url_allow_private = allow;
}

void
clawt_daemon_condition_url_test_reset_bytes(void)
{
	condition_url_bytes_read = 0;
}

guint64
clawt_daemon_condition_url_test_bytes_read(void)
{
	return condition_url_bytes_read;
}

void
clawt_daemon_condition_exec_test_reset_timeout(void)
{
	condition_exec_last_timeout = 0;
}

guint
clawt_daemon_condition_exec_test_last_timeout(void)
{
	return condition_exec_last_timeout;
}

/*
 * Whether a command on @computer goes on running after the daemon stops
 * waiting for it.  A container's and a distrobox's exec is a pod-bridge
 * call that runs to completion: the deadline passed to
 * clawt_computer_exec() only ends the wait, so the process, and the
 * bridge thread that asked for it, are left behind.  A host computer
 * kills its process group at the deadline itself.  A display computer
 * uses that exec.
 */
static gboolean
exec_outlives_its_deadline(
	ClawtComputer *computer
){
	return CLAWT_IS_CONTAINER_COMPUTER(computer) ||
	       CLAWT_IS_DISTROBOX_COMPUTER(computer);
}

GPtrArray *
clawt_daemon_condition_exec_argv(
	ClawtComputer       *computer,
	const gchar *const  *argv,
	gboolean             already_wrapped,
	guint                timeout_seconds,
	guint               *out_deadline,
	gboolean            *out_wrapped
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	guint timeout = (timeout_seconds > 0) ? timeout_seconds
	                                      : CLAWT_CONDITION_TIMEOUT_DEFAULT;
	gboolean wrap;
	guint i;

	/*
	 * already_wrapped is the caller's statement, not a look at argv[0].
	 * A command leaf whose command is itself `timeout --kill-after`
	 * still gets this outer timeout.  Crispy builds its own and says so.
	 */
	wrap = computer != NULL && exec_outlives_its_deadline(computer) &&
	       !already_wrapped;

	if (out_wrapped != NULL)
		*out_wrapped = wrap;

	/*
	 * timeout --kill-after=2 N bash -c SUPERVISOR bash ARGV...
	 * GNU timeout 9.x calls setpgid on itself before it forks, and the
	 * command stays in that group.  It does not put the command in a
	 * group of its own.  It sends TERM to that group at N seconds and
	 * KILL two seconds later, and only then.  A same-group TERM is
	 * not enough: a setsid child has left the group, a child can
	 * ignore TERM, and an argv that is itself timeout has already
	 * left the outer group before it starts the command, so the
	 * command is not in the outer group either.  SUPERVISOR
	 * (clawt_condition_reap_script) enters a pid namespace when it
	 * can, so the kernel kills every descendant when that pid 1
	 * exits, including a fork during teardown.  Otherwise it is a
	 * child subreaper and SIGKILLs descendants, and a fork after the
	 * last empty scan escapes.  It exits 124 rather than the
	 * command's status when the deadline fires, or when that scan
	 * gives up with someone still alive.  Nothing of ARGV is
	 * re-read: it is appended as it stands, as the shell's
	 * positional parameters.  The daemon waits N + 12 seconds as a
	 * backstop.  Crispy builds this same supervisor into its own
	 * argv and passes already_wrapped, so it is not wrapped twice.
	 * Without python3 the script exits 127 and names it, and that
	 * sentence is ERROR.
	 */
	if (wrap) {
		g_ptr_array_add(out, g_strdup("timeout"));
		g_ptr_array_add(out, g_strdup_printf(
			"--kill-after=%u", (guint)CONDITION_KILL_AFTER_SECONDS));
		g_ptr_array_add(out, g_strdup_printf("%u", timeout));
		g_ptr_array_add(out, g_strdup("bash"));
		g_ptr_array_add(out, g_strdup("-c"));
		g_ptr_array_add(out, g_strdup(clawt_condition_reap_script()));
		g_ptr_array_add(out, g_strdup("bash"));

		if (out_deadline != NULL)
			*out_deadline = timeout + CONDITION_KILL_AFTER_SECONDS +
			                CONDITION_EXEC_SLACK_SECONDS;
	} else if (out_deadline != NULL) {
		*out_deadline = timeout;
	}

	for (i = 0; argv != NULL && argv[i] != NULL; i++)
		g_ptr_array_add(out, g_strdup(argv[i]));

	g_ptr_array_add(out, NULL);

	return out;
}

/*
 * The last line of @text, ignoring trailing newlines, is exactly
 * @sentence.  A sentence earlier in the stream, or a prefix on the
 * same line, does not match.  The computer keeps the first 256 KiB of
 * a stream and drops the tail, so this is only meaningful for a stream
 * the command itself did not fill.
 */
static gboolean
last_line_is(
	const gchar *text,
	const gchar *sentence
){
	gsize sentence_len;
	const gchar *end;
	const gchar *line;

	if (text == NULL || sentence == NULL || sentence[0] == '\0')
		return FALSE;

	end = text + strlen(text);

	while (end > text && end[-1] == '\n')
		end--;

	sentence_len = strlen(sentence);

	if ((gsize)(end - text) < sentence_len)
		return FALSE;

	line = end - sentence_len;

	if (strncmp(line, sentence, sentence_len) != 0)
		return FALSE;

	if (line != text && line[-1] != '\n')
		return FALSE;

	return TRUE;
}

gboolean
clawt_daemon_condition_exec_is_supervise_refusal(
	gint         status,
	const gchar *stdout_text,
	const gchar *stderr_text
){
	/*
	 * stdout is ignored.  A command that quotes the sentence and
	 * exits 126 is the command's own status.  The supervisor writes
	 * the sentence as the last line of stderr, after discarding the
	 * command's stderr, because a sentence after the command on
	 * stdout is the part the 256 KiB prefix-keep cuts off.
	 */
	(void)stdout_text;

	if (status != 126 || stderr_text == NULL)
		return FALSE;

	if (last_line_is(stderr_text,
	                 "condition exec cannot supervise this command"))
		return TRUE;

	if (last_line_is(stderr_text,
	                 "condition exec cannot enter a pid namespace"))
		return TRUE;

	return FALSE;
}

/*
 * Runs argv on @place, that agent's computer, and nowhere else.  A missing
 * computer or an exec that never started is FALSE, which a command
 * leaf turns into ERROR.  A command that ran is TRUE at any exit, except
 * the exit of the timeout this function put round it, and except 127
 * when the supervisor says python3 is not installed.
 */
static gboolean
run_on_computer(
	ExecPlace            *place,
	const gchar          *agent_id,
	const gchar *const   *argv,
	guint                 timeout_seconds,
	gboolean              already_wrapped,
	GCancellable         *cancellable,
	gint                 *out_exit,
	gchar               **out_stdout,
	GError              **error
){
	ClawtComputer *computer;
	g_autoptr(ClawtExecResult) result = NULL;
	g_autoptr(GPtrArray) wrapped = NULL;
	guint deadline = 0;
	gboolean wrapped_here = FALSE;
	gint status;

	if (out_exit != NULL)
		*out_exit = -1;

	if (out_stdout != NULL)
		*out_stdout = NULL;

	computer = place->computer;

	if (computer == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "agent %s has no computer",
		            agent_id != NULL ? agent_id : "(none)");
		return FALSE;
	}

	if (timeout_seconds == 0)
		timeout_seconds = CLAWT_CONDITION_TIMEOUT_DEFAULT;

	condition_exec_last_timeout = timeout_seconds;

	wrapped = clawt_daemon_condition_exec_argv(computer, argv,
	                                           already_wrapped,
	                                           timeout_seconds, &deadline,
	                                           &wrapped_here);
	result = clawt_computer_exec(computer,
	                             (const gchar *const *)wrapped->pdata,
	                             place->workspace, deadline, cancellable,
	                             error);

	if (result == NULL)
		return FALSE;

	status = clawt_exec_result_get_exit_status(result);

	/*
	 * The supervisor refuses before it can watch the command, the
	 * fallback scan cannot be trusted, or the user-namespace setup
	 * failed after it was entered.  126 is that refusal only when
	 * the sentence is the last line of stderr.  A command that
	 * quotes the sentence and exits 126 is not this case.  127 is
	 * the missing-python3 sentence on stdout; crispy's own "not
	 * installed" 127 has different text and is left for that leaf.
	 */
	if (status == 127) {
		const gchar *text = clawt_exec_result_get_stdout(result);

		if (text != NULL &&
		    g_strstr_len(text, -1,
		                 "python3 is not installed on this computer")
		    != NULL) {
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                    "python3 is not installed on this computer");
			return FALSE;
		}
	}

	if (clawt_daemon_condition_exec_is_supervise_refusal(
		status,
		clawt_exec_result_get_stdout(result),
		clawt_exec_result_get_stderr(result))) {
		const gchar *err = clawt_exec_result_get_stderr(result);

		if (last_line_is(err,
		                 "condition exec cannot enter a pid namespace")) {
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                    "condition exec cannot enter a pid namespace");
			return FALSE;
		}

		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "condition exec cannot supervise this command");
		return FALSE;
	}

	/*
	 * 124 is timeout's TERM, 137 its KILL.  A command that exits 124 of
	 * its own accord on one of these computers reads the same; the
	 * crispy leaf has the same ambiguity, and it is documented.
	 */
	if (wrapped_here && (status == 124 || status == 128 + 9)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
		            "the command ran past its %u-second timeout and was "
		            "killed", timeout_seconds);
		return FALSE;
	}

	if (out_exit != NULL)
		*out_exit = status;

	if (out_stdout != NULL)
		*out_stdout = clawt_utf8_cap(
			clawt_exec_result_get_stdout(result), CLAWT_CONDITION_STDOUT_CAP);

	return TRUE;
}

static gboolean
daemon_command(
	const gchar         *agent_id,
	const gchar *const  *argv,
	guint                timeout_seconds,
	gboolean             already_wrapped,
	GCancellable        *cancellable,
	gint                *out_exit,
	gchar              **out_stdout,
	gpointer             user_data,
	GError             **error
){
	g_autoptr(ExecPlace) place = NULL;

	/*
	 * A check the routine runner has cancelled -- the daemon is stopping
	 * -- touches nothing of the daemon from here on.  The runner waits
	 * for its workers, but not for ever (clawt_routine_runner_drain()).
	 */
	if (cancellable != NULL && g_cancellable_is_cancelled(cancellable)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED,
		                    "the check was cancelled");
		return FALSE;
	}

	/*
	 * Before run_on_computer(), which records the timeout seam.  A
	 * refusal must leave that seam at 0.
	 */
	place = exec_place(user_data, agent_id, read_permitted_exec_place,
	                   cancellable, error);

	if (place == NULL)
		return FALSE;

	return run_on_computer(place, agent_id, argv, timeout_seconds,
	                       already_wrapped, cancellable, out_exit,
	                       out_stdout, error);
}

/* ── URL ─────────────────────────────────────────────────────────── */

typedef struct {
	const gchar  *host;
	gchar        *refused;
	GCancellable *cancel;
} UrlGuard;

static void
on_condition_network(
	SoupMessage        *message,
	GSocketClientEvent  event,
	GIOStream          *connection,
	gpointer            user_data
){
	UrlGuard *guard = user_data;
	g_autoptr(GSocketAddress) remote = NULL;
	GInetAddress *address;

	(void)message;

	if (event != G_SOCKET_CLIENT_CONNECTED ||
	    !G_IS_SOCKET_CONNECTION(connection))
		return;

	remote = g_socket_connection_get_remote_address(
		G_SOCKET_CONNECTION(connection), NULL);

	if (remote == NULL || !G_IS_INET_SOCKET_ADDRESS(remote)) {
		g_free(guard->refused);
		guard->refused = g_strdup(
			"the connection reached something that is not an internet address");
		g_cancellable_cancel(guard->cancel);
		return;
	}

	address = g_inet_socket_address_get_address(
		G_INET_SOCKET_ADDRESS(remote));

	if (!clawt_net_address_is_public(address)) {
		g_autofree gchar *text = g_inet_address_to_string(address);

		g_free(guard->refused);
		guard->refused = g_strdup_printf(
			"%s reached the private or reserved address %s, which "
			"clawtilla does not fetch from", guard->host, text);
		g_cancellable_cancel(guard->cancel);
	}
}

static gboolean
host_is_public(
	const gchar   *host,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GInetAddress) literal = NULL;
	g_autoptr(GResolver) resolver = NULL;
	GList *addresses;
	GList *link;

	literal = g_inet_address_new_from_string(host);

	if (literal != NULL) {
		if (clawt_net_address_is_public(literal))
			return TRUE;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "%s is a private or reserved address, which "
		            "clawtilla does not fetch from", host);
		return FALSE;
	}

	resolver = g_resolver_get_default();
	addresses = g_resolver_lookup_by_name(resolver, host, cancellable, error);

	if (addresses == NULL)
		return FALSE;

	for (link = addresses; link != NULL; link = link->next) {
		GInetAddress *address = link->data;

		if (!clawt_net_address_is_public(address)) {
			g_autofree gchar *text = g_inet_address_to_string(address);

			g_resolver_free_addresses(addresses);
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
			            "%s resolves to the private or reserved address %s, "
			            "which clawtilla does not fetch from", host, text);
			return FALSE;
		}
	}

	g_resolver_free_addresses(addresses);
	return TRUE;
}

/* The check's cancellable fired.  Cancel the read, not the check. */
static void
cancel_url_read(
	GCancellable *check,
	gpointer      read_cancel
){
	(void)check;
	g_cancellable_cancel(read_cancel);
}

/*
 * Seen while soup_session_send() is still inside
 * soup_message_io_run_until_read(), which returns before
 * soup_session_send() splices a body it expects to requeue.
 * The cancellable passed to soup_session_send() is the queue
 * item's cancellable: libsoup 3.6 and 3.8 ref it, they do not
 * wrap it.  Cancelling it here makes that splice return without
 * reading.  got-headers has already stored the status.
 */
typedef struct {
	GCancellable *cancel;
	gboolean      misdirected;
} UrlSendStop;

static void
on_url_got_headers(
	SoupMessage *message,
	gpointer     user_data
){
	UrlSendStop *stop = user_data;

	if (soup_message_get_status(message) != SOUP_STATUS_MISDIRECTED_REQUEST)
		return;

	stop->misdirected = TRUE;
	g_cancellable_cancel(stop->cancel);
}

/*
 * Pull at most CLAWT_CONDITION_STDOUT_CAP+1 bytes off the response.
 * The extra byte is how a longer body is told from one that ended on
 * the cap, and it is not kept.  The check's cancellable is linked onto
 * a cancellable of this read: stopping at the cap cancels only the
 * read, so the rest of the tree is not cancelled with it.
 *
 * @out_truncated is set when the body went past the cap.  NULL with
 * @error set when the request failed.  The returned bytes are the
 * prefix only, so the allocation does not grow with the body.
 */
static GBytes *
read_url_body(
	SoupSession   *session,
	SoupMessage   *message,
	GCancellable  *check_cancel,
	gboolean      *out_truncated,
	GError       **error
){
	g_autoptr(GCancellable) mine = g_cancellable_new();
	g_autoptr(GInputStream) stream = NULL;
	g_autoptr(GByteArray) buf = NULL;
	g_autoptr(GError) local = NULL;
	gulong link = 0;
	guint8 chunk[4096];
	gsize total = 0;
	const gsize limit = (gsize)CLAWT_CONDITION_STDOUT_CAP + 1;
	gboolean truncated = FALSE;
	UrlSendStop stop;
	gulong stop_id = 0;

	if (out_truncated != NULL)
		*out_truncated = FALSE;

	if (check_cancel != NULL)
		link = g_cancellable_connect(check_cancel,
		                             G_CALLBACK(cancel_url_read),
		                             mine, NULL);

	/*
	 * A 421 is requeued even with SOUP_MESSAGE_NO_REDIRECT.
	 * expected_to_be_requeued() returns true for it before that
	 * flag is consulted, and soup_session_send() then splices the
	 * body -- up to 8 MiB, then once more after the single retry --
	 * before this function is given a stream.  got-headers runs
	 * first.  Cancelling this read there skips the splice.  The
	 * leaf reports the 421 as an error: the body was not fetched.
	 */
	stop.cancel = mine;
	stop.misdirected = FALSE;
	stop_id = g_signal_connect(message, "got-headers",
	                           G_CALLBACK(on_url_got_headers), &stop);

	stream = soup_session_send(session, message, mine, &local);

	if (stop_id != 0)
		g_signal_handler_disconnect(message, stop_id);

	if (stream == NULL) {
		if (link != 0)
			g_cancellable_disconnect(check_cancel, link);

		if (stop.misdirected) {
			g_clear_error(&local);
			g_set_error_literal(
				&local, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				"the URL answered 421 Misdirected Request; "
				"clawtilla does not read that body");
		}

		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}

	/*
	 * This message is sent with NO_REDIRECT.  clawt_http_check_redirect()
	 * turns a 301, 302, 303, 307 or 308 into an error when that flag is
	 * set, and a URL leaf reports the 3xx as its status instead.  The
	 * read below is still the cap.
	 */
	(void)message;

	buf = g_byte_array_sized_new(limit);

	while (total < limit) {
		gsize want = limit - total;
		gssize n;

		if (want > sizeof(chunk))
			want = sizeof(chunk);

		n = g_input_stream_read(stream, chunk, want, mine, &local);

		if (n < 0) {
			if (link != 0)
				g_cancellable_disconnect(check_cancel, link);

			g_input_stream_close(stream, NULL, NULL);
			g_propagate_error(error, g_steal_pointer(&local));
			return NULL;
		}

		if (n == 0)
			break;

		g_byte_array_append(buf, chunk, (guint)n);
		total += (gsize)n;
	}

	if (link != 0)
		g_cancellable_disconnect(check_cancel, link);

	condition_url_bytes_read += (guint64)total;
	truncated = total > (gsize)CLAWT_CONDITION_STDOUT_CAP;

	if (truncated) {
		gsize keep = (gsize)CLAWT_CONDITION_STDOUT_CAP;

		/* Closing drops the rest.  Do not read it to drain. */
		g_cancellable_cancel(mine);
		g_input_stream_close(stream, NULL, NULL);

		while (keep > 0 && keep < buf->len &&
		       (buf->data[keep] & 0xc0) == 0x80)
			keep--;

		g_byte_array_set_size(buf, (guint)keep);
	} else {
		g_input_stream_close(stream, NULL, NULL);
	}

	if (out_truncated != NULL)
		*out_truncated = truncated;

	return g_byte_array_free_to_bytes((GByteArray *)g_steal_pointer(&buf));
}

/*
 * The URL leaf's timeout in seconds.  The reader every other leaf uses:
 * a whole number of seconds or a duration ("30s", "5m"), which is what
 * validation accepts.  Reading it as an int read "45s" as 0 and fell
 * back to the default without saying so.  An hour or more is the
 * default too, as it always was.
 */
guint
clawt_daemon_condition_url_timeout(
	JsonObject *fields
){
	guint timeout;

	if (fields == NULL)
		return CLAWT_CONDITION_TIMEOUT_DEFAULT;

	timeout = clawt_condition_leaf_timeout(fields);

	if (timeout < 1 || timeout >= 3600)
		return CLAWT_CONDITION_TIMEOUT_DEFAULT;

	return timeout;
}

/*
 * On the main loop.  Why @agent_id's network forbids the daemon fetching
 * for it, or an empty string when it does not.
 */
static gpointer
read_network_refusal(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	ClawtAgent *agent = (self->agents != NULL && agent_id != NULL)
		? clawt_agent_manager_get(self->agents, agent_id) : NULL;
	const gchar *network = NULL;
	const gchar *gated;

	(void)fields;
	(void)now_us;
	(void)error;

	if (agent != NULL)
		network = clawt_enum_to_nick(
			CLAWT_TYPE_RUNTIME_NETWORK,
			clawt_agent_config_get_enum(
				clawt_agent_get_config(agent), "runtime.network"));

	gated = clawt_egress_url_wait_refusal(network);

	return g_strdup(gated != NULL ? gated : "");
}

static JsonObject *
query_url(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	JsonObject             *fields,
	GError                **error
){
	const gchar *url;
	const gchar *agent_id;
	g_autofree gchar *refusal = NULL;
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GMainContext) mine = NULL;
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) local = NULL;
	UrlGuard guard;
	JsonObject *fact;
	gsize size = 0;
	const guint8 *data;
	guint timeout;
	guint status;
	gboolean truncated = FALSE;

	url = field_string(fields, "url");

	if (url == NULL || *url == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "the URL leaf has no url");
		return NULL;
	}

	/*
	 * The seam is the body-cap test's loopback server.  It skips the
	 * private-address refusal only.  The egress gate still applies.
	 */
	if (!condition_url_allow_private)
		refusal = clawt_net_url_refusal(url);

	if (refusal != NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		                    refusal);
		return NULL;
	}

	agent_id = clawt_condition_context_get_agent(ctx);

	{
		g_autofree gchar *gated = clawt_daemon_condition_on_main(
			self, agent_id, NULL, 0, read_network_refusal, g_free,
			ctx->cancellable, error);

		if (gated == NULL)
			return NULL;

		if (*gated != '\0') {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_PERMISSION_DENIED, gated);
			return NULL;
		}
	}

	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);

	if (uri == NULL || g_uri_get_host(uri) == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "the URL has no host");
		return NULL;
	}

	timeout = clawt_daemon_condition_url_timeout(fields);

	/*
	 * A context of our own, not the daemon's.  The synchronous send
	 * runs a loop on the thread-default context, and the thread-default
	 * of a worker that was given none is the process default -- the
	 * daemon's loop, which this thread must not iterate.
	 */
	mine = g_main_context_new();
	g_main_context_push_thread_default(mine);

	guard.host = g_uri_get_host(uri);
	guard.refused = NULL;
	guard.cancel = (ctx != NULL && ctx->cancellable != NULL)
		? ctx->cancellable : g_cancellable_new();

	if (!condition_url_allow_private &&
	    !host_is_public(guard.host, guard.cancel, &local)) {
		if (ctx == NULL || ctx->cancellable == NULL)
			g_object_unref(guard.cancel);

		g_main_context_pop_thread_default(mine);
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}

	session = clawt_http_session_new_with_options(
		"timeout", timeout,
		"user-agent", "clawtilla-wait",
		"proxy-resolver", NULL,
		NULL);
	message = clawt_http_message_new("GET", url, CLAWT_HTTP_NO_CREDENTIALS);

	if (message == NULL) {
		if (ctx == NULL || ctx->cancellable == NULL)
			g_object_unref(guard.cancel);

		g_main_context_pop_thread_default(mine);
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "the URL cannot be requested");
		return NULL;
	}

	/*
	 * A 3xx is this leaf's status.  libsoup otherwise follows it and,
	 * before the next request, reads the redirect body, up to 8 MiB.
	 * NO_REDIRECT returns that 3xx.  The leaf does not hop, so the
	 * address in Location is not fetched and does not skip the
	 * public-address guard.
	 *
	 * A 401 or 407 is the same read.  soup_session_send splices the
	 * body when it expects a requeue.  Removing the session's auth
	 * manager does not stop that: with the feature gone,
	 * expected_to_be_requeued still returns true (!feature), and the
	 * body is read anyway.  It returns false only when the manager
	 * is on the session and this message disables it.  The manager
	 * stays.  Nothing on this session authenticates.
	 */
	soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	soup_message_disable_feature(message, SOUP_TYPE_AUTH_MANAGER);

	/*
	 * The connected-address check cancels a private target.  The seam
	 * is the only reason a loopback fetch is in here, so it stays off
	 * that check too.
	 */
	if (!condition_url_allow_private)
		g_signal_connect(message, "network-event",
		                 G_CALLBACK(on_condition_network), &guard);

	body = read_url_body(session, message, guard.cancel, &truncated, &local);

	if (!condition_url_allow_private)
		g_signal_handlers_disconnect_by_data(message, &guard);
	status = soup_message_get_status(message);

	if (ctx == NULL || ctx->cancellable == NULL)
		g_object_unref(guard.cancel);

	g_main_context_pop_thread_default(mine);

	if (guard.refused != NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		                    guard.refused);
		g_free(guard.refused);
		return NULL;
	}

	g_free(guard.refused);

	if (body == NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}

	data = g_bytes_get_data(body, &size);

	/*
	 * Past the cap the fact keeps the prefix and says it was cut.
	 * contains and json still see that prefix; the leaf is not an
	 * error just because the rest was dropped.  read_url_body()
	 * already stopped at the cap, so size here is the prefix.
	 */
	fact = json_object_new();
	json_object_set_int_member(fact, "status", (gint64)status);
	json_object_set_boolean_member(fact, "truncated", truncated);
	{
		g_autofree gchar *raw = g_strndup((const gchar *)data, size);
		g_autofree gchar *valid = g_utf8_make_valid(raw, -1);

		json_object_set_string_member(fact, "body", valid);
	}

	return fact;
}

/* ── Files, on the host workspace the file wait already uses ────── */

/* Content is read here, in the daemon, never by running a command. */
static gboolean
file_content_wanted(
	JsonObject *fields
){
	return json_object_has_member(fields, "contains") ||
	       json_object_has_member(fields, "matches") ||
	       json_object_has_member(fields, "lines_matching") ||
	       json_object_has_member(fields, "table") ||
	       json_object_has_member(fields, "json_path") ||
	       json_object_has_member(fields, "yaml_path");
}

static JsonObject *
query_file(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	JsonObject             *fields,
	const gchar            *agent_id,
	GError                **error
){
	const gchar *path;
	const gchar *glob;
	g_autofree gchar *workspace = NULL;
	JsonObject *fact;
	gboolean exists = FALSE;
	gint64 size = 0;
	gint64 mtime = 0;
	gint64 count = 0;

	path = field_string(fields, "path");
	glob = field_string(fields, "glob");
	workspace = clawt_daemon_condition_on_main(self, agent_id, NULL, 0,
	                                           read_workspace, g_free,
	                                           ctx->cancellable, error);

	if (workspace == NULL)
		return NULL;

	if (glob != NULL && *glob != '\0') {
		g_autofree gchar *copy = g_strdup(glob);
		gchar *slash = strrchr(copy, '/');
		const gchar *pattern;
		const gchar *dir_rel;
		gboolean missing = FALSE;
		int fd;
		DIR *listing = NULL;

		if (slash == NULL) {
			pattern = copy;
			dir_rel = ".";
		} else {
			*slash = '\0';
			pattern = slash + 1;
			dir_rel = (*copy != '\0') ? copy : ".";
		}

		/*
		 * One directory, opened from the workspace fd with
		 * O_NOFOLLOW.  A glob counts names in that directory and
		 * does not walk into children.  A missing directory is a
		 * count of zero.  A symlink, including one swapped in after
		 * the workspace fd is open, is a refusal and lists nothing.
		 */
		fd = clawt_wait_open_in_workspace(workspace, dir_rel, TRUE,
		                                  &missing, error);

		if (fd < 0 && !missing)
			return NULL;

		if (fd >= 0) {
			struct dirent *ent;

			listing = fdopendir(fd);

			if (listing == NULL) {
				gint saved = errno;

				close(fd);
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				            "%s cannot be examined: %s", dir_rel,
				            g_strerror(saved));
				return NULL;
			}

			while ((ent = readdir(listing)) != NULL) {
				if (g_strcmp0(ent->d_name, ".") == 0 ||
				    g_strcmp0(ent->d_name, "..") == 0)
					continue;

				if (g_pattern_match_simple(pattern, ent->d_name))
					count++;
			}

			closedir(listing);
		}

		fact = json_object_new();
		json_object_set_boolean_member(fact, "exists", count > 0);
		json_object_set_int_member(fact, "count", count);
		json_object_set_int_member(fact, "size", 0);
		json_object_set_int_member(fact, "mtime", 0);
		return fact;
	}

	if (!clawt_wait_stat_in_workspace(workspace, path, &exists, &size,
	                                  &mtime, error))
		return NULL;

	fact = json_object_new();
	json_object_set_boolean_member(fact, "exists", exists);
	json_object_set_int_member(fact, "size", size);
	json_object_set_int_member(fact, "mtime", mtime);
	json_object_set_int_member(fact, "count", exists ? 1 : 0);

	/*
	 * The leaf compares.  This only attaches the text, through the
	 * same open a stat uses.  A file that vanished between the stat
	 * and the read is not there, which the leaf treats as false.
	 */
	if (file_content_wanted(fields) && exists) {
		g_autofree gchar *text = NULL;

		if (!clawt_wait_read_in_workspace(workspace, path, &text, error)) {
			json_object_unref(fact);
			return NULL;
		}

		if (text == NULL)
			json_object_set_boolean_member(fact, "exists", FALSE);
		else
			json_object_set_string_member(fact, "content", text);
	}

	return fact;
}

/* ── Agents, computers, mailboxes ────────────────────────────────── */

static const gchar *
agent_fact_state(
	ClawtAgent *agent
){
	ClawtAgentState state;

	if (agent == NULL)
		return "stopped";

	state = clawt_agent_get_state(agent);

	if (state == CLAWT_AGENT_STATE_ERROR)
		return "error";

	if (state == CLAWT_AGENT_STATE_RUNNING ||
	    state == CLAWT_AGENT_STATE_DEGRADED) {
		if (clawt_agent_get_busy(agent))
			return "busy";

		return "idle";
	}

	return "stopped";
}

/* On the main loop. */
static gpointer
read_agent(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	ClawtAgent *agent = NULL;
	ClawtMailbox *mailbox;
	JsonObject *fact;
	guint depth = 0;

	(void)fields;
	(void)now_us;
	(void)error;

	if (self->agents != NULL && agent_id != NULL)
		agent = clawt_agent_manager_get(self->agents, agent_id);

	if (agent != NULL) {
		mailbox = clawt_agent_get_mailbox(agent);

		if (mailbox != NULL)
			depth = clawt_mailbox_depth(mailbox);
	}

	fact = json_object_new();
	json_object_set_string_member(fact, "state", agent_fact_state(agent));
	json_object_set_int_member(fact, "queue", (gint64)depth);
	return fact;
}

static JsonObject *
query_computer(
	ClawtDaemon    *self,
	const gchar    *agent_id,
	GCancellable   *cancellable,
	GError        **error
){
	static const gchar *const argv[] = { "true", NULL };
	g_autoptr(ExecPlace) place = NULL;
	JsonObject *fact;
	gint exit_status = -1;
	gboolean reachable = FALSE;

	/* Not asked at all is not "no": a busy daemon says nothing of it. */
	place = exec_place(self, agent_id, read_exec_place, cancellable, error);

	if (place == NULL)
		return NULL;

	/*
	 * No computer, or a command that did not run, is unreachable.
	 * That is the fact.  It is not an error: the leaf is asking
	 * whether the computer answers, and "no" is an answer.
	 */
	if (place->computer != NULL &&
	    run_on_computer(place, agent_id, argv, CLAWT_CONDITION_TIMEOUT_DEFAULT,
	                    FALSE, cancellable, &exit_status, NULL, NULL))
		reachable = exit_status == 0;

	fact = json_object_new();
	json_object_set_boolean_member(fact, "reachable", reachable);
	return fact;
}

/* On the main loop. */
static gpointer
read_mailbox(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	ClawtAgent *agent;
	ClawtMailbox *mailbox;
	JsonObject *fact;

	(void)fields;
	(void)now_us;

	if (self->agents == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    "there is no agent manager");
		return NULL;
	}

	agent = clawt_agent_manager_get(self->agents, agent_id);

	if (agent == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no agent called %s",
		            agent_id != NULL ? agent_id : "(none)");
		return NULL;
	}

	mailbox = clawt_agent_get_mailbox(agent);
	fact = json_object_new();
	json_object_set_int_member(fact, "depth",
	                           mailbox != NULL
	                               ? (gint64)clawt_mailbox_depth(mailbox)
	                               : 0);
	return fact;
}

/* ── Tasks, decisions, events, routines, git ─────────────────────── */

static JsonObject *
query_task(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	GError                **error
){
	JsonObject *fact;
	JsonArray *rows;
	g_autofree gchar *cursor = NULL;
	gint64 now_sec;

	if (self->task_store == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    "the task store is not open");
		return NULL;
	}

	rows = json_array_new();
	now_sec = clawt_condition_context_get_now(ctx) / G_USEC_PER_SEC;

	/*
	 * Pages of 100 until there is no next one, or CONDITION_TASK_CAP.
	 * Each page waits for the store's own thread (VENTURE #242), after
	 * every write queued before it; this runs on a condition worker,
	 * never the main loop.
	 */
	while (json_array_get_length(rows) < CONDITION_TASK_CAP) {
		ClawtTaskQuery query;
		g_autoptr(ClawtTaskPage) page = NULL;
		guint i;

		memset(&query, 0, sizeof(query));
		query.state = -1;
		query.limit = CLAWT_TASK_STORE_PAGE;
		if (cursor != NULL)
			clawt_task_cursor_parse(cursor, &query.before,
			                        &query.before_id);
		page = clawt_task_store_list_page(self->task_store, &query, error);

		if (page == NULL) {
			json_array_unref(rows);
			return NULL;
		}

		for (i = 0; i < page->tasks->len &&
		     json_array_get_length(rows) < CONDITION_TASK_CAP; i++) {
			ClawtTask *task = g_ptr_array_index(page->tasks, i);
			g_autoptr(JsonObject) row = json_object_new();
			JsonNode *node;
			const gchar *assignee;
			const gchar *project;
			gint64 created;
			gint64 age;

			assignee = clawt_task_get_assignee(task);
			project = clawt_task_get_project(task);
			created = clawt_task_get_created_at(task);
			age = now_sec - created;

			if (age < 0)
				age = 0;

			json_object_set_string_member(row, "assignee",
			                              assignee != NULL ? assignee : "");
			json_object_set_string_member(
				row, "state",
				clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
				                   (gint)clawt_task_get_state(task)));
			json_object_set_string_member(row, "project",
			                              project != NULL ? project : "");
			json_object_set_int_member(row, "age_seconds", age);
			node = json_node_new(JSON_NODE_OBJECT);
			json_node_set_object(node, row);
			json_array_add_element(rows, node);
		}

		g_free(cursor);
		cursor = g_steal_pointer(&page->next);

		if (cursor == NULL)
			break;
	}

	fact = json_object_new();
	{
		JsonNode *node = json_node_new(JSON_NODE_ARRAY);

		json_node_set_array(node, rows);
		json_object_set_member(fact, "rows", node);
	}
	json_array_unref(rows);
	return fact;
}

/* On the main loop. */
static gpointer
read_decision(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	g_autoptr(GPtrArray) open = NULL;
	JsonObject *fact;
	gint64 now_sec;
	gint64 oldest = 0;
	guint i;

	(void)agent_id;
	(void)fields;

	if (self->decisions == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    "the decision store is not open");
		return NULL;
	}

	open = clawt_decision_store_list(self->decisions, TRUE);
	now_sec = now_us / G_USEC_PER_SEC;

	for (i = 0; open != NULL && i < open->len; i++) {
		ClawtDecision *decision = g_ptr_array_index(open, i);
		gint64 age = now_sec - clawt_decision_get_created_at(decision);

		if (age > oldest)
			oldest = age;
	}

	fact = json_object_new();
	json_object_set_int_member(fact, "pending",
	                           open != NULL ? (gint64)open->len : 0);
	json_object_set_int_member(fact, "oldest_age_seconds", oldest);
	return fact;
}

/* On the main loop.  The agents of the team @fields names, as members. */
static gpointer
read_team(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	JsonObject *members = json_object_new();
	GPtrArray *agents;
	guint i;

	(void)agent_id;
	(void)now_us;
	(void)error;

	agents = (self->config != NULL) ? clawt_config_get_agents(self->config)
	                                : NULL;

	for (i = 0; agents != NULL && i < agents->len; i++) {
		ClawtAgentConfig *config = g_ptr_array_index(agents, i);

		if (g_strcmp0(clawt_agent_config_get_string(config, "team"),
		              field_string(fields, "team")) == 0)
			json_object_set_boolean_member(
				members, clawt_agent_config_get_id(config), TRUE);
	}

	return members;
}

/*
 * An event is about an agent as its subject or as its `agent` detail: a
 * routine's or a task's event has its own id for a subject.
 */
static gboolean
event_matches(
	ClawtEvent  *event,
	JsonObject  *fields,
	JsonObject  *team,
	gint64       since_us
){
	const gchar *kind = field_string(fields, "event");
	const gchar *agent = field_string(fields, "agent");
	const gchar *subject = clawt_event_get_subject(event);
	const gchar *detail = clawt_event_get_detail(event, "agent");

	if (clawt_event_get_timestamp(event) <= since_us)
		return FALSE;

	if (kind != NULL && g_strcmp0(kind, clawt_event_get_kind(event)) != 0)
		return FALSE;

	if (agent != NULL && g_strcmp0(agent, subject) != 0 &&
	    g_strcmp0(agent, detail) != 0)
		return FALSE;

	if (team != NULL &&
	    (subject == NULL || !json_object_has_member(team, subject)) &&
	    (detail == NULL || !json_object_has_member(team, detail)))
		return FALSE;

	return TRUE;
}

static JsonObject *
query_event(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	JsonObject             *fields,
	GError                **error
){
	g_autoptr(GPtrArray) events = NULL;
	g_autoptr(JsonObject) team = NULL;
	JsonObject *fact;
	gint64 since_us = 0;
	gint64 count = 0;
	guint i;

	if (self->log == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    "the event log is not open");
		return NULL;
	}

	if (fields != NULL && json_object_has_member(fields, "since_us"))
		since_us = json_object_get_int_member(fields, "since_us");

	if (field_string(fields, "team") != NULL) {
		team = fact_on_main(self, ctx, NULL, fields, read_team, error);

		if (team == NULL)
			return NULL;
	}

	/*
	 * The log is told the agent, when the leaf named one, so the cap
	 * counts events about that agent.  About it, not only with it as
	 * their subject: filtered by subject, routine.turned_off and every
	 * task event were dropped before their `agent` detail was looked at
	 * (#1001).  A team filter has to see every event, so it stops at
	 * CONDITION_EVENT_CAP of the most recent.
	 *
	 * The log is told the window.  It was applied only to what came
	 * back, so a look at the last minute read every day kept, once a
	 * minute for each condition that waits on an event (VENTURE #933).
	 */
	events = clawt_event_log_read_about(self->log,
	                                    field_string(fields, "agent"),
	                                    since_us, CONDITION_EVENT_CAP,
	                                    ctx->cancellable);

	for (i = 0; events != NULL && i < events->len; i++) {
		if (event_matches(g_ptr_array_index(events, i), fields, team,
		                  since_us))
			count++;
	}

	fact = json_object_new();
	json_object_set_int_member(fact, "count", count);
	return fact;
}

/*
 * How a run whose task is in @state went.  A run that started used to be
 * "succeeded" there and then, so a routine waiting for another's work
 * woke before it was done, and woke all the same when it failed.
 */
static const gchar *
run_outcome(
	ClawtTaskState state
){
	/* every state named, no default: -Wswitch catches the next one */
	switch (state) {
	case CLAWT_TASK_COMPLETED:
	case CLAWT_TASK_CHOSEN:
	case CLAWT_TASK_NOT_CHOSEN:
		return "succeeded";

	case CLAWT_TASK_FAILED:
	case CLAWT_TASK_CANCELLED:
	case CLAWT_TASK_STALLED:
		return "failed";

	case CLAWT_TASK_PENDING:
	case CLAWT_TASK_RUNNING:
	case CLAWT_TASK_UNASSIGNED:
	case CLAWT_TASK_BLOCKED:
	case CLAWT_TASK_REVIEW:
	case CLAWT_TASK_RANKING:
	case CLAWT_TASK_AWAITING_PICK:
		return "running";
	}

	return "unknown";
}

/* On the main loop: the runner's records. */
static gpointer
read_routine(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	JsonObject   *fields,
	gint64        now_us,
	GError      **error
){
	ClawtRunState state = CLAWT_RUN_NEVER;
	const gchar *routine = field_string(fields, "routine");
	const gchar *task_id = NULL;
	JsonObject *fact;
	const gchar *last = "never";

	(void)agent_id;
	(void)now_us;
	(void)error;

	if (self->routines != NULL) {
		clawt_routine_runner_last_run(self->routines, routine, &state, NULL);
		task_id = clawt_routine_runner_last_task(self->routines, routine);
	}

	fact = json_object_new();

	if (state == CLAWT_RUN_OK) {
		ClawtTask *task = (self->tasks != NULL)
			? clawt_task_manager_get(self->tasks, task_id) : NULL;

		last = "unknown";

		if (task != NULL)
			last = run_outcome(clawt_task_get_state(task));
		else if (task_id != NULL)
			json_object_set_string_member(fact, "task", task_id);
	} else if (state == CLAWT_RUN_FAILED)
		last = "failed";

	json_object_set_string_member(fact, "last", last);
	return fact;
}

static JsonObject *
query_routine(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	JsonObject             *fields,
	GError                **error
){
	const gchar *id = field_string(fields, "routine");
	JsonObject *fact;

	if (id == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "the routine leaf has no routine");
		return NULL;
	}

	/*
	 * The same rule as the leaf: another agent's routine is a fleet
	 * read.  A routine that is not saved is "never", not a refusal.
	 */
	if (clawt_condition_context_is_others_routine(ctx, id) &&
	    !clawt_condition_context_may_fleet(ctx, error))
		return NULL;

	fact = fact_on_main(self, ctx, NULL, fields, read_routine, error);

	/*
	 * A task that finished before this daemon started is only in the
	 * store, which is read here, on the worker.  One the store has
	 * forgotten too leaves the run unknown: neither succeeded nor failed.
	 */
	if (fact != NULL && json_object_has_member(fact, "task") &&
	    self->task_store != NULL) {
		g_autoptr(ClawtTask) task = clawt_task_store_get(
			self->task_store, json_object_get_string_member(fact, "task"));

		if (task != NULL)
			json_object_set_string_member(
				fact, "last", run_outcome(clawt_task_get_state(task)));
	}

	return fact;
}

static JsonObject *
query_git(
	ClawtDaemon            *self,
	ClawtConditionContext  *ctx,
	JsonObject             *fields,
	GError                **error
){
	const gchar *repo;
	const gchar *ref;
	const gchar *tag;
	const gchar *agent_id;
	g_autoptr(ExecPlace) place = NULL;
	g_autofree gchar *sha = NULL;
	g_autofree gchar *tags_text = NULL;
	g_auto(GStrv) lines = NULL;
	JsonObject *fact;
	JsonArray *tags;
	gint exit_status = -1;
	guint i;

	repo = field_string(fields, "repo");
	ref = field_string(fields, "ref");

	if (repo == NULL || *repo == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "the git leaf has no repo");
		return NULL;
	}

	if (ref == NULL || *ref == '\0')
		ref = "HEAD";

	if (repo[0] == '-' || ref[0] == '-' ||
	    strchr(repo, '\n') != NULL || strchr(ref, '\n') != NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "the git repo or ref is not a path git can be given");
		return NULL;
	}

	tag = field_string(fields, "tag");

	agent_id = clawt_condition_context_get_agent(ctx);

	/*
	 * git does not go through daemon_command().  The same permission,
	 * before either git process, for the same reason: a withdrawn
	 * clawtilla_computer_exec must not start one.
	 */
	place = exec_place(self, agent_id, read_permitted_exec_place,
	                   ctx->cancellable, error);

	if (place == NULL)
		return NULL;

	/*
	 * The leaf's own timeout, inside the same 1..3599 clamp validation
	 * enforces.  An hour or more that reached here is the default, not
	 * a multi-hour git.  Both git commands share it.
	 */
	{
		guint timeout = clawt_condition_leaf_timeout(fields);

		if (timeout < 1 || timeout > CLAWT_CONDITION_TIMEOUT_MAX)
			timeout = CLAWT_CONDITION_TIMEOUT_DEFAULT;

		{
			const gchar *rev_argv[] = {
				"git", "-C", repo, "rev-parse", ref, NULL
			};

			if (!run_on_computer(place, agent_id, rev_argv, timeout, FALSE,
			                     ctx->cancellable,
			                     &exit_status, &sha, error))
				return NULL;
		}

		if (exit_status != 0) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "git could not read %s in %s", ref, repo);
			return NULL;
		}

		g_strchomp(sha);

		/*
		 * Only the tag asked about.  The whole list was cut at the
		 * output limit, so in a repository with thousands of tags one
		 * that sorted late was never seen.
		 */
		if (tag != NULL && *tag != '\0') {
			const gchar *tag_argv[] = {
				"git", "-C", repo, "tag", "--list", "--", tag, NULL
			};
			g_autoptr(GError) local = NULL;

			if (!run_on_computer(place, agent_id, tag_argv, timeout, FALSE,
			                     ctx->cancellable,
			                     &exit_status, &tags_text, &local) ||
			    exit_status != 0) {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
				            "git could not list tags in %s%s%s", repo,
				            local != NULL ? ": " : "",
				            local != NULL ? local->message : "");
				return NULL;
			}
		}
	}

	tags = json_array_new();
	lines = g_strsplit(tags_text != NULL ? tags_text : "", "\n", -1);

	for (i = 0; lines[i] != NULL; i++) {
		if (lines[i][0] == '\0')
			continue;

		json_array_add_string_element(tags, lines[i]);
	}

	fact = json_object_new();
	json_object_set_string_member(fact, "sha", sha);
	{
		JsonNode *node = json_node_new(JSON_NODE_ARRAY);

		json_node_set_array(node, tags);
		json_object_set_member(fact, "tags", node);
	}
	json_array_unref(tags);
	return fact;
}

static const gchar *
subject_agent(
	ClawtConditionContext *ctx,
	JsonObject            *fields
){
	const gchar *named = field_string(fields, "agent");

	if (named != NULL && *named != '\0')
		return named;

	return clawt_condition_context_get_agent(ctx);
}

static JsonObject *
daemon_query(
	ClawtConditionContext *ctx,
	const gchar           *kind,
	JsonObject            *fields,
	gpointer               user_data,
	GError               **error
){
	ClawtDaemon *self = user_data;

	/* As daemon_command(): a cancelled check reads nothing more. */
	if (ctx != NULL && ctx->cancellable != NULL &&
	    g_cancellable_is_cancelled(ctx->cancellable)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED,
		                    "the check was cancelled");
		return NULL;
	}

	if (g_strcmp0(kind, "url") == 0)
		return query_url(self, ctx, fields, error);

	if (g_strcmp0(kind, "file") == 0)
		return query_file(self, ctx, fields, subject_agent(ctx, fields),
		                  error);

	if (g_strcmp0(kind, "agent") == 0)
		return fact_on_main(self, ctx, subject_agent(ctx, fields), fields,
		                    read_agent, error);

	if (g_strcmp0(kind, "computer") == 0)
		return query_computer(self, subject_agent(ctx, fields),
		                      ctx->cancellable, error);

	if (g_strcmp0(kind, "mailbox") == 0)
		return fact_on_main(self, ctx, subject_agent(ctx, fields), fields,
		                    read_mailbox, error);

	if (g_strcmp0(kind, "task") == 0)
		return query_task(self, ctx, error);

	if (g_strcmp0(kind, "decision") == 0)
		return fact_on_main(self, ctx, NULL, fields, read_decision, error);

	if (g_strcmp0(kind, "event") == 0)
		return query_event(self, ctx, fields, error);

	if (g_strcmp0(kind, "routine") == 0)
		return query_routine(self, ctx, fields, error);

	if (g_strcmp0(kind, "git") == 0)
		return query_git(self, ctx, fields, error);

	/* crispy, venture, usage, integration, connector: their own file. */
	{
		JsonObject *fact = NULL;

		if (clawt_daemon_condition_service_query(self, ctx, kind, fields,
		                                         &fact, error))
			return fact;
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
	            "there is no fact called %s",
	            kind != NULL ? kind : "(none)");
	return NULL;
}

/* ── What the runner is given ────────────────────────────────────── */

ClawtConditionContext *
clawt_daemon_condition_context(
	ClawtDaemon *self,
	const gchar *agent_id
){
	ClawtConditionContext *ctx;

	ctx = clawt_condition_context_new(agent_id);
	clawt_condition_context_set_command(ctx, daemon_command, self);
	clawt_condition_context_set_query(ctx, daemon_query, self);
	clawt_condition_context_set_config(ctx, self->config);

	/*
	 * Fleet reads stay on clawt_condition_may_read_fleet().  Setting
	 * allow-fleet here would skip that check for every routine.
	 */
	return ctx;
}

ClawtConditionContext *
clawt_daemon_routine_context(
	ClawtRoutineRunner *runner,
	const gchar        *agent_id,
	gpointer            user_data
){
	(void)runner;

	return clawt_daemon_condition_context(user_data, agent_id);
}

void
clawt_daemon_condition_incident(
	ClawtRoutineRunner *runner,
	const gchar        *routine_id,
	const gchar        *agent_id,
	const gchar        *reason,
	gpointer            user_data
){
	ClawtDaemon *self = user_data;

	(void)runner;

	if (self->incidents == NULL)
		return;

	clawt_incident_desk_raise(self->incidents, CLAWT_INCIDENT_ROUTINE_FAILED,
	                          agent_id, NULL, routine_id, reason);
}

void
clawt_daemon_condition_disable(
	ClawtRoutineRunner *runner,
	const gchar        *routine_id,
	gpointer            user_data
){
	ClawtDaemon *self = user_data;
	ClawtRoutine *routine;
	g_autoptr(GError) error = NULL;

	(void)runner;

	if (self->config == NULL || routine_id == NULL)
		return;

	routine = clawt_config_get_routine(self->config, routine_id);

	if (routine == NULL)
		return;

	/*
	 * A lock the operator set between the check and this callback
	 * wins.  The runner already refused to call this when it saw the
	 * lock; this is the second look, at save time.
	 */
	if (clawt_routine_get_boolean(routine, "locked"))
		return;

	clawt_routine_set_boolean(routine, "enabled", FALSE);

	if (!clawt_config_save(self->config, &error))
		g_warning("routine %s: could not save enabled false: %s",
		          routine_id,
		          error != NULL ? error->message : "no reason");
}
