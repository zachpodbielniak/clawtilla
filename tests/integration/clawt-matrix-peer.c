/*
 * clawt-matrix-peer.c - The other side of a live Matrix verification
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A helper for tests/test-matrix-live-integration.sh (VENTURE #730), not a
 * test of its own and not part of the hermetic suite.  It is a second
 * Matrix client built on the same matrix-glib the agent's libreclaw runs,
 * standing where a person with Element would stand:
 *
 *   - it signs in with an access token, starts end-to-end encryption and
 *     syncs (memory stores: it is a fresh device every run);
 *   - it opens an encrypted direct chat with the agent;
 *   - it accepts each verification the agent sends -- in the room or,
 *     with --allow-plaintext, to its device -- prints the seven
 *     emoji and the three numbers, and confirms or denies them when told;
 *   - it sends a message into the chat and prints what the agent answers,
 *     saying whether that answer arrived encrypted.
 *
 * The script drives it over a pipe, one line each way.  What it prints
 * (stdout, one event per line, nothing else goes there):
 *
 *   SYNCED <device>            the first sync is done
 *   ROOM <room id>             the direct chat exists
 *   JOINED                     the agent joined it
 *   REQUEST <flow> <kind>      the agent asked to verify (kind: in-room or
 *                              to-device); accepted
 *   STATE <state>              each step of that flow
 *   SAS <e1> ... <e7>          the emoji, in order
 *   DECIMALS <a> <b> <c>       the three numbers
 *   VERIFIED                   both MACs checked: the agent's device is ours
 *   CANCELLED <code> <reason>  the flow ended any other way
 *   SENT                       a `send` was handed to the send queue
 *   RECV <0|1> <body>          the agent said something; 1 = it was encrypted
 *   ERROR <text>               something failed; the peer exits 1
 *
 * and, on a call, the lines clawt-matrix-peer-call.c lists.
 *
 * What it reads (stdin): `match`, `mismatch`, `send <text>`, `quit`; and
 * for a call (tests/test-call-matrix-integration.sh) `call`, `videocall`,
 * `joincall` (rings nobody), `listen`, `speak <wav file>`, `hangup`.
 *
 * --sabotage=wrong-sas prints a SAS that is not the one it computed (the
 * emoji rotated by one) and confirms it anyway when told `match`: a
 * screen that lies.  It exists so the test can be shown failing when the
 * two screens disagree, rather than only passing when they agree.
 *
 * Every wait has an end: --deadline (seconds) ends the whole run with
 * exit status 3 and an ERROR line, whatever it was doing.
 */

#include <glib.h>
#include <glib-unix.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <matrix-glib.h>

#include "clawt-matrix-peer-call.h"

#define PEER_DEFAULT_DEADLINE_S (300)

typedef struct {
	GMainLoop                 *loop;
	gint                       exit_code;

	/* options */
	gchar                     *homeserver;
	gchar                     *user_id;
	gchar                     *token_file;
	gchar                     *agent_id;
	gchar                     *sabotage;
	gboolean                   allow_plaintext;
	gboolean                   share_all;
	gchar                     *join_id;      /* a chat it is invited to */

	/* the client */
	gchar                     *token;
	gchar                     *device_id;
	MatrixHttp                *http;
	MatrixClient              *client;
	MatrixCryptoMachine       *machine;
	gulong                     synced_id;
	gulong                     request_id;

	/* the chat */
	gboolean                   synced_once;
	gboolean                   creating;
	gchar                     *room_id;
	MatrixRoom                *room;
	MatrixTimeline            *timeline;
	gulong                     timeline_id;
	gboolean                   joined_said;
	GHashTable                *said_events;

	/* the verification */
	MatrixVerificationRequest *request;
	gulong                     state_id;
	MatrixVerificationState    last_state;
	gboolean                   state_said;

	PeerCall                  *call;

	/* stdin */
	GIOChannel                *input;
	guint                      input_id;
} Peer;

/*
 * say:
 * @fmt: a printf format
 *
 * One line on stdout, flushed at once: the script is waiting on it with
 * a deadline, and a line sitting in a buffer reads as a hang.
 */
static void
say(
	const gchar *fmt,
	...
) G_GNUC_PRINTF(1, 2);

static void
say(
	const gchar *fmt,
	...
){
	va_list args;
	g_autofree gchar *line = NULL;

	va_start(args, fmt);
	line = g_strdup_vprintf(fmt, args);
	va_end(args);

	fprintf(stdout, "%s\n", line);
	fflush(stdout);
}

/*
 * one_line:
 * @text: (nullable): text from the other side
 *
 * The text with every control character turned into a space, so a
 * multi-line answer is one protocol line and cannot forge another.
 *
 * Returns: (transfer full): the flattened text
 */
static gchar *
one_line(const gchar *text)
{
	gchar *out;
	gchar *p;

	out = g_strdup(text != NULL ? text : "");
	for (p = out; *p != '\0'; p++) {
		if ((guchar)*p < 0x20 || *p == 0x7f)
			*p = ' ';
	}
	return out;
}

/*
 * peer_fail:
 * @self: the peer
 * @what: what was being done
 * @error: (nullable): why it failed
 *
 * Reports the failure on the protocol and ends the run with status 1.
 */
static void
peer_fail(
	Peer         *self,
	const gchar  *what,
	const GError *error
){
	g_autofree gchar *why = one_line(error != NULL ? error->message
	                                               : "no reason given");

	say("ERROR %s: %s", what, why);
	self->exit_code = 1;
	g_main_loop_quit(self->loop);
}

/* ------------------------------------------------------------------ */
/* The verification                                                   */
/* ------------------------------------------------------------------ */

/*
 * state_nick:
 * @state: a verification state
 *
 * Returns: (transfer none): the state's enum nick, or "unknown"
 */
static const gchar *
state_nick(MatrixVerificationState state)
{
	GEnumClass *klass;
	GEnumValue *value;
	const gchar *nick;

	klass = g_type_class_ref(MATRIX_TYPE_VERIFICATION_STATE);
	value = g_enum_get_value(klass, (gint)state);
	nick = value != NULL ? value->value_nick : "unknown";
	g_type_class_unref(klass);
	return nick;
}

/*
 * say_sas:
 * @self: the peer
 *
 * The emoji and numbers this side computed -- or, sabotaged, a set
 * rotated by one, which is what a lying screen would show.
 */
static void
say_sas(Peer *self)
{
	g_auto(GStrv) emoji = NULL;
	g_autoptr(GString) line = NULL;
	guint16 first;
	guint16 second;
	guint16 third;
	guint n;
	guint i;
	guint shift;

	emoji = matrix_verification_request_get_sas_emoji(self->request);
	n = emoji != NULL ? g_strv_length(emoji) : 0;
	if (n != MATRIX_SAS_EMOJI_COUNT) {
		peer_fail(self, "the SAS has no seven emoji", NULL);
		return;
	}

	shift = g_strcmp0(self->sabotage, "wrong-sas") == 0 ? 1 : 0;
	line = g_string_new("SAS");
	for (i = 0; i < n; i++)
		g_string_append_printf(line, " %s", emoji[(i + shift) % n]);
	say("%s", line->str);

	if (matrix_verification_request_get_sas_decimals(self->request, &first,
	                                                 &second, &third))
		say("DECIMALS %u %u %u", (guint)first, (guint)second,
		    (guint)third);
}

/*
 * on_request_state:
 *
 * Every step of the flow, once each.  The SAS is said when the keys are
 * exchanged; the flow's end is said and the request let go of.
 */
static void
on_request_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Peer *self = user_data;
	MatrixVerificationRequest *request = MATRIX_VERIFICATION_REQUEST(object);
	MatrixVerificationState state;
	g_autofree gchar *reason = NULL;

	(void)pspec;

	state = matrix_verification_request_get_state(request);
	if (self->state_said && state == self->last_state)
		return;
	self->state_said = TRUE;
	self->last_state = state;
	say("STATE %s", state_nick(state));

	switch (state) {
	case MATRIX_VERIFICATION_STATE_KEYS_EXCHANGED:
		say_sas(self);
		break;
	case MATRIX_VERIFICATION_STATE_DONE:
		say("VERIFIED");
		break;
	case MATRIX_VERIFICATION_STATE_CANCELLED:
		reason = one_line(
			matrix_verification_request_get_cancel_reason(request));
		say("CANCELLED %s %s",
		    matrix_verification_request_get_cancel_code(request) != NULL
		        ? matrix_verification_request_get_cancel_code(request)
		        : "-",
		    reason);
		break;
	case MATRIX_VERIFICATION_STATE_REQUESTED:
	case MATRIX_VERIFICATION_STATE_READY:
	case MATRIX_VERIFICATION_STATE_STARTED:
	case MATRIX_VERIFICATION_STATE_CONFIRMED:
	case MATRIX_VERIFICATION_STATE_RECIPROCATED:
		break;
	}
}

/*
 * on_verification_request:
 *
 * A flow from the agent is accepted at once (the person clicked Accept);
 * the agent starts SAS once both sides are ready.  A flow from anybody
 * else is not ours and is left alone.
 */
static void
on_verification_request(
	MatrixCryptoMachine       *machine,
	MatrixVerificationRequest *request,
	gpointer                   user_data
){
	Peer *self = user_data;
	g_autoptr(GError) error = NULL;

	(void)machine;

	if (g_strcmp0(matrix_verification_request_get_other_user_id(request),
	              self->agent_id) != 0)
		return;
	/* A flow that ended makes way for the next (the test verifies in
	 * the room, then to this device); one still open does not. */
	if (self->request != NULL) {
		MatrixVerificationState was =
			matrix_verification_request_get_state(self->request);

		if (was != MATRIX_VERIFICATION_STATE_DONE &&
		    was != MATRIX_VERIFICATION_STATE_CANCELLED) {
			say("ERROR a second verification arrived while one was "
			    "open");
			return;
		}
		g_signal_handler_disconnect(self->request, self->state_id);
		self->state_id = 0;
		g_clear_object(&self->request);
	}

	self->request = g_object_ref(request);
	self->state_said = FALSE;
	say("REQUEST %s %s",
	    matrix_verification_request_get_flow_id(request) != NULL
	        ? matrix_verification_request_get_flow_id(request) : "-",
	    matrix_verification_request_get_room_id(request) != NULL
	        ? "in-room" : "to-device");
	self->state_id = g_signal_connect(request, "notify::state",
	                                  G_CALLBACK(on_request_state), self);

	if (matrix_verification_request_get_state(request) ==
	        MATRIX_VERIFICATION_STATE_REQUESTED &&
	    !matrix_verification_request_is_we_started(request) &&
	    !matrix_verification_request_accept(request, &error)) {
		peer_fail(self, "accepting the verification", error);
		return;
	}
	on_request_state(G_OBJECT(request), NULL, self);
}

/* ------------------------------------------------------------------ */
/* The chat                                                           */
/* ------------------------------------------------------------------ */

/*
 * say_event:
 * @self: the peer
 * @event: a timeline event
 *
 * An m.room.message from the agent, once it is readable, said once.
 * An encrypted one not yet decrypted waits for its key
 * (MatrixEncryptedEvent:decrypted), and is said when that arrives.
 */
static void say_event(Peer *self, MatrixEvent *event);

static void
on_event_decrypted(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	say_event((Peer *)user_data, MATRIX_EVENT(object));
}

static void
say_event(
	Peer        *self,
	MatrixEvent *event
){
	MatrixEvent *readable;
	JsonObject *content;
	const gchar *event_id;
	const gchar *msgtype;
	const gchar *body;
	g_autofree gchar *flat = NULL;
	gboolean encrypted;

	if (g_strcmp0(matrix_event_get_sender(event), self->agent_id) != 0)
		return;
	event_id = matrix_event_get_event_id(event);
	if (event_id == NULL || g_hash_table_contains(self->said_events,
	                                              event_id))
		return;

	encrypted = MATRIX_IS_ENCRYPTED_EVENT(event);
	readable = encrypted
	         ? matrix_encrypted_event_get_decrypted(
	               MATRIX_ENCRYPTED_EVENT(event))
	         : event;
	if (readable == NULL) {
		/* Once per event: the notify handler lives as long as it. */
		if (g_object_get_data(G_OBJECT(event), "clawt-peer-wait") == NULL) {
			g_object_set_data(G_OBJECT(event), "clawt-peer-wait",
			                  GINT_TO_POINTER(1));
			g_signal_connect(event, "notify::decrypted",
			                 G_CALLBACK(on_event_decrypted), self);
		}
		return;
	}
	if (g_strcmp0(matrix_event_get_event_type(readable),
	              "m.room.message") != 0)
		return;

	content = matrix_event_get_content(readable);
	msgtype = content != NULL
	        ? json_object_get_string_member_with_default(content, "msgtype",
	                                                     NULL)
	        : NULL;
	body = content != NULL
	     ? json_object_get_string_member_with_default(content, "body", NULL)
	     : NULL;
	/* What a person reads: the in-room verification request is an
	 * m.room.message too (msgtype m.key.verification.request), with a
	 * fallback body no answer should ever be mistaken for. */
	if (body == NULL || (g_strcmp0(msgtype, "m.text") != 0 &&
	                     g_strcmp0(msgtype, "m.notice") != 0))
		return;

	g_hash_table_add(self->said_events, g_strdup(event_id));
	flat = one_line(body);
	say("RECV %d %s", encrypted ? 1 : 0, flat);
}

/*
 * on_timeline_changed:
 *
 * Each event added to the chat's timeline is looked at once.
 */
static void
on_timeline_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	Peer *self = user_data;
	guint i;

	(void)removed;

	for (i = position; i < position + added; i++) {
		g_autoptr(MatrixEvent) event = g_list_model_get_item(model, i);

		if (event != NULL)
			say_event(self, event);
	}
}

static void
say_line(const gchar *line)
{
	say("%s", line);
}

/*
 * watch_room:
 * @self: the peer
 *
 * Once the client knows the chat: follow its timeline (and say what is
 * there already), then report the agent's join the first time a sync
 * shows it.
 */
static void
watch_room(Peer *self)
{
	MatrixRoomMember *member;
	guint n;
	guint i;

	if (self->room_id == NULL)
		return;

	if (self->room == NULL) {
		MatrixRoom *room = matrix_client_get_room(self->client,
		                                          self->room_id);

		if (room == NULL)
			return;
		self->room = g_object_ref(room);
		peer_call_watch(self->client, room, self->machine, self->agent_id,
		                say_line);
		self->timeline = g_object_ref(matrix_room_get_timeline(room));
		self->timeline_id = g_signal_connect(self->timeline,
		                                     "items-changed",
		                                     G_CALLBACK(on_timeline_changed),
		                                     self);
		n = g_list_model_get_n_items(G_LIST_MODEL(self->timeline));
		for (i = 0; i < n; i++) {
			g_autoptr(MatrixEvent) event =
				g_list_model_get_item(G_LIST_MODEL(self->timeline), i);

			say_event(self, event);
		}
	}

	if (self->joined_said)
		return;
	member = matrix_room_get_member(self->room, self->agent_id);
	if (member != NULL &&
	    matrix_room_member_get_membership(member) == MATRIX_MEMBERSHIP_JOIN) {
		self->joined_said = TRUE;
		say("JOINED");
	}
}

static void
on_dm_created(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Peer *self = user_data;
	g_autoptr(GError) error = NULL;
	gchar *room_id;

	room_id = matrix_client_create_dm_finish(MATRIX_CLIENT(source), result,
	                                         &error);
	if (room_id == NULL) {
		peer_fail(self, "creating the encrypted chat", error);
		return;
	}
	self->room_id = room_id;
	say("ROOM %s", room_id);
	watch_room(self);
}

static void
on_room_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Peer *self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = matrix_client_join_room_finish(
		MATRIX_CLIENT(source), result, &error);

	if (room_id == NULL) {
		peer_fail(self, "joining the chat", error);
		return;
	}
	self->room_id = g_steal_pointer(&room_id);
	say("ROOM %s", self->room_id);
	watch_room(self);
}

/*
 * on_synced:
 *
 * The first sync makes the chat (the agent is invited to it, encrypted);
 * every sync after looks at it again for the agent's join.
 */
static void
on_synced(
	MatrixSyncProvider *provider,
	gboolean            initial,
	gpointer            user_data
){
	Peer *self = user_data;

	(void)provider;
	(void)initial;

	if (!self->synced_once) {
		self->synced_once = TRUE;
		say("SYNCED %s", self->device_id);
	}
	if (self->room_id == NULL && !self->creating) {
		self->creating = TRUE;
		if (self->join_id != NULL) {
			matrix_client_join_room_async(self->client, self->join_id, NULL,
			                              NULL, on_room_joined, self);
			return;
		}
		matrix_client_create_dm_async(self->client, self->agent_id, TRUE,
		                              NULL, on_dm_created, self);
		return;
	}
	watch_room(self);
}

/*
 * send_text:
 * @self: the peer
 * @text: the message
 *
 * An m.text into the chat.  The room is encrypted, so the send queue
 * encrypts it (and shares the room key with the agent's device first).
 */
static void
send_text(
	Peer        *self,
	const gchar *text
){
	g_autoptr(JsonObject) content = NULL;
	g_autoptr(GError) error = NULL;
	MatrixEvent *echo;

	if (self->room == NULL) {
		peer_fail(self, "sending", NULL);
		return;
	}
	content = json_object_new();
	json_object_set_string_member(content, "msgtype", "m.text");
	json_object_set_string_member(content, "body", text);
	echo = matrix_room_send_event(self->room, "m.room.message", content,
	                              &error);
	if (echo == NULL) {
		peer_fail(self, "sending", error);
		return;
	}
	say("SENT");
}

/* ------------------------------------------------------------------ */
/* The commands                                                       */
/* ------------------------------------------------------------------ */

/*
 * start_call:
 * @self: the peer
 * @video: with a camera
 * @ring: whether the agent is rung
 *
 * Calls the agent in the chat; one call at a time, the last one let go.
 */
static void
start_call(
	Peer     *self,
	gboolean  video,
	gboolean  ring
){
	if (self->room == NULL) {
		peer_fail(self, "calling with no chat", NULL);
		return;
	}
	g_clear_pointer(&self->call, peer_call_free);
	self->call = peer_call_new(self->client, self->room, self->machine,
	                           self->agent_id, video, ring, say_line);
}

/*
 * run_command:
 * @self: the peer
 * @line: one line from stdin, without its newline
 */
static void
run_command(
	Peer        *self,
	const gchar *line
){
	g_autoptr(GError) error = NULL;

	if (g_strcmp0(line, "quit") == 0) {
		g_main_loop_quit(self->loop);
	} else if (g_strcmp0(line, "match") == 0) {
		if (self->request == NULL ||
		    !matrix_verification_request_confirm_sas(self->request,
		                                             &error))
			peer_fail(self, "confirming the SAS", error);
	} else if (g_strcmp0(line, "mismatch") == 0) {
		if (self->request == NULL)
			peer_fail(self, "denying the SAS", NULL);
		else
			matrix_verification_request_mismatch_sas(self->request);
	} else if (g_str_has_prefix(line, "send ")) {
		send_text(self, line + strlen("send "));
	} else if (g_strcmp0(line, "call") == 0 ||
	           g_strcmp0(line, "videocall") == 0) {
		start_call(self, line[0] == 'v', TRUE);
	} else if (g_strcmp0(line, "joincall") == 0) {
		start_call(self, FALSE, FALSE);
	} else if (self->call != NULL && g_strcmp0(line, "listen") == 0) {
		peer_call_listen(self->call);
	} else if (self->call != NULL && g_strcmp0(line, "hangup") == 0) {
		peer_call_hang_up(self->call);
	} else if (self->call != NULL && g_str_has_prefix(line, "speak ")) {
		if (!peer_call_speak(self->call, line + strlen("speak "), &error))
			peer_fail(self, "speaking", error);
	} else if (line[0] != '\0') {
		say("ERROR unknown command: %s", line);
	}
}

/*
 * on_input:
 *
 * stdin is read on the loop, a line at a time, so a command never
 * holds up the sync or the verification that is running beside it.
 * The end of input quits: the script that drove the peer has gone.
 */
static gboolean
on_input(
	GIOChannel   *channel,
	GIOCondition  condition,
	gpointer      user_data
){
	Peer *self = user_data;
	g_autofree gchar *line = NULL;
	g_autoptr(GError) error = NULL;
	gsize terminator = 0;
	GIOStatus status;

	(void)condition;

	status = g_io_channel_read_line(channel, &line, NULL, &terminator,
	                                &error);
	if (status == G_IO_STATUS_AGAIN)
		return G_SOURCE_CONTINUE;
	if (status != G_IO_STATUS_NORMAL) {
		self->input_id = 0;
		g_main_loop_quit(self->loop);
		return G_SOURCE_REMOVE;
	}
	line[terminator] = '\0';
	run_command(self, line);
	return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Signing in                                                         */
/* ------------------------------------------------------------------ */

static void
on_machine_started(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Peer *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!matrix_crypto_machine_start_finish(MATRIX_CRYPTO_MACHINE(source),
	                                        result, &error)) {
		peer_fail(self, "starting encryption", error);
		return;
	}

	self->request_id = g_signal_connect(self->machine,
	                                    "verification-request",
	                                    G_CALLBACK(on_verification_request),
	                                    self);
	self->synced_id = g_signal_connect(
		matrix_client_get_sync_provider(self->client), "synced",
		G_CALLBACK(on_synced), self);
	matrix_client_start_sync(self->client);
}

static void
on_store_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Peer *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!matrix_client_load_from_store_finish(MATRIX_CLIENT(source), result,
	                                          &error)) {
		peer_fail(self, "loading the store", error);
		return;
	}

	self->machine = matrix_crypto_machine_new(self->client, NULL);
	/* matrix-glib sends a to-device SAS in the clear; a peer that is to
	 * take part in one must accept plaintext verification messages, as
	 * the agent must (encryption_verify_allow_plaintext). */
	matrix_crypto_machine_set_verification_allow_plaintext(
		self->machine, self->allow_plaintext);
	/* Element's default, where lattice's is verified devices only. */
	if (self->share_all) {
		g_autoptr(MatrixCryptoPolicy) policy =
			matrix_crypto_machine_get_policy(self->machine);

		matrix_crypto_policy_set_share_keys_with(policy,
		                                         MATRIX_KEY_SHARE_ALL);
		matrix_crypto_machine_set_policy(self->machine, policy);
	}
	matrix_crypto_machine_start_async(self->machine, NULL,
	                                  on_machine_started, self);
}

/*
 * on_whoami:
 *
 * The token names its device; encryption needs it.  Then the client,
 * on memory stores: a new device every run, nothing left on disk.
 */
static void
on_whoami(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Peer *self = user_data;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(MatrixSession) session = NULL;
	g_autoptr(MatrixStore) store = NULL;
	g_autoptr(MatrixSecretStore) secrets = NULL;
	JsonObject *obj;
	const gchar *who;
	const gchar *device;

	reply = matrix_http_request_finish(MATRIX_HTTP(source), result, NULL,
	                                   &error);
	if (reply == NULL) {
		peer_fail(self, "whoami", error);
		return;
	}
	obj = JSON_NODE_HOLDS_OBJECT(reply) ? json_node_get_object(reply) : NULL;
	who = obj != NULL
	    ? json_object_get_string_member_with_default(obj, "user_id", NULL)
	    : NULL;
	device = obj != NULL
	       ? json_object_get_string_member_with_default(obj, "device_id",
	                                                    NULL)
	       : NULL;
	if (g_strcmp0(who, self->user_id) != 0 || device == NULL) {
		peer_fail(self, "whoami names another account or no device", NULL);
		return;
	}
	self->device_id = g_strdup(device);

	store = MATRIX_STORE(matrix_store_memory_new());
	secrets = MATRIX_SECRET_STORE(matrix_secret_store_memory_new());
	self->client = matrix_client_new(self->http, secrets, store);
	matrix_client_set_sync_mode(self->client, MATRIX_SYNC_MODE_V2);

	session = matrix_session_new(self->homeserver, self->user_id,
	                             self->device_id, self->token);
	if (!matrix_client_set_session(self->client, session, &error)) {
		peer_fail(self, "setting the session", error);
		return;
	}
	matrix_client_load_from_store_async(self->client, NULL,
	                                    on_store_loaded, self);
}

/*
 * on_deadline:
 *
 * Nothing may hang: the whole run has an end.
 */
static gboolean
on_deadline(gpointer user_data)
{
	Peer *self = user_data;

	say("ERROR the peer's deadline passed");
	self->exit_code = 3;
	g_main_loop_quit(self->loop);
	return G_SOURCE_REMOVE;
}

/*
 * on_signal:
 *
 * SIGTERM or SIGINT from the script's cleanup: leave the loop so the
 * process exits rather than lingering half way through a request.
 */
static gboolean
on_signal(gpointer user_data)
{
	Peer *self = user_data;

	self->exit_code = 2;
	g_main_loop_quit(self->loop);
	return G_SOURCE_REMOVE;
}

/*
 * peer_clear:
 * @self: the peer
 *
 * Disconnects everything that points at @self, then drops the objects.
 */
static void
peer_clear(Peer *self)
{
	g_clear_pointer(&self->call, peer_call_free);
	if (self->input_id != 0)
		g_source_remove(self->input_id);
	g_clear_pointer(&self->input, g_io_channel_unref);
	if (self->request != NULL && self->state_id != 0)
		g_signal_handler_disconnect(self->request, self->state_id);
	g_clear_object(&self->request);
	if (self->timeline != NULL && self->timeline_id != 0)
		g_signal_handler_disconnect(self->timeline, self->timeline_id);
	g_clear_object(&self->timeline);
	g_clear_object(&self->room);
	if (self->client != NULL) {
		if (self->synced_id != 0)
			g_signal_handler_disconnect(
				matrix_client_get_sync_provider(self->client),
				self->synced_id);
		matrix_client_stop_sync(self->client);
	}
	if (self->machine != NULL) {
		if (self->request_id != 0)
			g_signal_handler_disconnect(self->machine, self->request_id);
		matrix_crypto_machine_stop(self->machine);
	}
	g_clear_object(&self->machine);
	g_clear_object(&self->client);
	g_clear_object(&self->http);
	g_clear_pointer(&self->said_events, g_hash_table_unref);
	g_clear_pointer(&self->loop, g_main_loop_unref);
	g_free(self->homeserver);
	g_free(self->user_id);
	g_free(self->token_file);
	g_free(self->agent_id);
	g_free(self->sabotage);
	g_free(self->room_id);
	g_free(self->device_id);
	if (self->token != NULL)
		memset(self->token, 0, strlen(self->token));
	g_free(self->token);
}

static void
print_license(void)
{
	g_print("clawt-matrix-peer -- part of clawtilla\n"
	        "Copyright (C) 2026\n"
	        "License: AGPL-3.0-or-later "
	        "<https://www.gnu.org/licenses/agpl-3.0.html>\n"
	        "This is free software: you are free to change and "
	        "redistribute it.\n"
	        "There is NO WARRANTY, to the extent permitted by law.\n");
}

gint
main(
	gint   argc,
	gchar *argv[]
){
	Peer self;
	gint deadline = PEER_DEFAULT_DEADLINE_S;
	gboolean license = FALSE;
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(GError) error = NULL;
	gchar *raw = NULL;
	gint code;
	GOptionEntry entries[] = {
		{ "homeserver", 0, 0, G_OPTION_ARG_STRING, NULL,
		  "Homeserver base URL (loopback http is allowed)", "URL" },
		{ "user", 0, 0, G_OPTION_ARG_STRING, NULL,
		  "This client's Matrix user id", "@USER:SERVER" },
		{ "token-file", 0, 0, G_OPTION_ARG_FILENAME, NULL,
		  "A file holding this client's access token", "FILE" },
		{ "agent", 0, 0, G_OPTION_ARG_STRING, NULL,
		  "The agent's Matrix user id", "@USER:SERVER" },
		{ "sabotage", 0, 0, G_OPTION_ARG_STRING, NULL,
		  "wrong-sas: show a SAS that is not the computed one", "MODE" },
		{ "allow-plaintext", 0, 0, G_OPTION_ARG_NONE, NULL,
		  "Accept plaintext verification messages (to-device SAS)", NULL },
		{ "share-all", 0, 0, G_OPTION_ARG_NONE, NULL,
		  "Share message keys with unverified devices, as Element does",
		  NULL },
		{ "join", 0, 0, G_OPTION_ARG_STRING, NULL,
		  "Join this chat, which it is invited to, instead of making one",
		  "ROOM" },
		{ "deadline", 0, 0, G_OPTION_ARG_INT, NULL,
		  "End the whole run after this many seconds (default 300)", "S" },
		{ "license", 0, 0, G_OPTION_ARG_NONE, NULL,
		  "Print the license and exit", NULL },
		{ NULL, 0, 0, 0, NULL, NULL, NULL }
	};

	memset(&self, 0, sizeof(self));
	entries[0].arg_data = &self.homeserver;
	entries[1].arg_data = &self.user_id;
	entries[2].arg_data = &self.token_file;
	entries[3].arg_data = &self.agent_id;
	entries[4].arg_data = &self.sabotage;
	entries[5].arg_data = &self.allow_plaintext;
	entries[6].arg_data = &self.share_all;
	entries[7].arg_data = &self.join_id;
	entries[8].arg_data = &deadline;
	entries[9].arg_data = &license;

	context = g_option_context_new("- the other side of a live Matrix "
	                               "verification");
	g_option_context_add_main_entries(context, entries, NULL);
	g_option_context_set_description(context,
		"Driven over stdin/stdout by tests/test-matrix-live-integration.sh;\n"
		"see the comment at the top of clawt-matrix-peer.c for the lines.\n"
		"\n"
		"Examples:\n"
		"  clawt-matrix-peer --homeserver http://127.0.0.1:8448 \\\n"
		"      --user @peer:localhost --token-file peer.token \\\n"
		"      --agent @agent:localhost\n"
		"  echo match | clawt-matrix-peer ... --sabotage=wrong-sas "
		"--deadline 60\n");
	if (!g_option_context_parse(context, &argc, &argv, &error)) {
		g_printerr("clawt-matrix-peer: %s\n", error->message);
		return 2;
	}
	if (license) {
		print_license();
		return 0;
	}
	if (self.homeserver == NULL || self.user_id == NULL ||
	    self.token_file == NULL || self.agent_id == NULL || deadline <= 0) {
		g_printerr("clawt-matrix-peer: --homeserver, --user, --token-file "
		           "and --agent are required, --deadline positive\n");
		return 2;
	}
	if (!g_file_get_contents(self.token_file, &raw, NULL, &error)) {
		g_printerr("clawt-matrix-peer: %s\n", error->message);
		return 2;
	}
	self.token = g_strdup(g_strstrip(raw));
	memset(raw, 0, strlen(raw));
	g_free(raw);

	self.loop = g_main_loop_new(NULL, FALSE);
	self.said_events = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                         g_free, NULL);
	g_timeout_add_seconds((guint)deadline, on_deadline, &self);
	g_unix_signal_add(SIGTERM, on_signal, &self);
	g_unix_signal_add(SIGINT, on_signal, &self);

	self.input = g_io_channel_unix_new(STDIN_FILENO);
	self.input_id = g_io_add_watch(self.input, G_IO_IN | G_IO_HUP | G_IO_ERR,
	                               on_input, &self);

	self.http = matrix_http_new_with_context(self.homeserver, TRUE, NULL,
	                                         &error);
	if (self.http == NULL) {
		g_printerr("clawt-matrix-peer: %s\n", error->message);
		peer_clear(&self);
		return 2;
	}
	matrix_http_set_access_token(self.http, self.token);
	matrix_http_request_async(self.http, "GET",
	                          "/_matrix/client/v3/account/whoami", NULL, NULL,
	                          MATRIX_HTTP_FLAG_NONE, NULL, on_whoami, &self);

	g_main_loop_run(self.loop);

	code = self.exit_code;
	peer_clear(&self);
	return code;
}
