/*
 * clawt-web.h - Shared declarations for clawtilla-web
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawtilla-web is a thin client like every other one: a ClawtClient over
 * the daemon's socket, and a fold over one event stream.  What is
 * different is that the fold happens on the server and the result is
 * HTML, so the thing at the far end is a browser rather than a widget
 * tree.
 *
 * The rule this file exists to keep is parity.  Every feature the GTK
 * client has must exist here, and every feature added here must exist
 * there -- checked by tools/clawt-client-parity.sh rather than
 * remembered, because two clients drifting apart is invisible until
 * somebody reaches for the half that was not built.
 */

#pragma once

#include <clawtilla.h>
#include <htmx-glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_WEB_WATCHER_NAME:
 *
 * What this client calls itself when it subscribes to a screen.
 *
 * One name for the whole process rather than one per browser, and
 * deliberately: two browsers pointed at the same clawtilla-web share a
 * watch, which is what they would get anyway -- the daemon grabs once
 * per interval whoever is looking. Per-browser names would mean two
 * leases to expire and nothing gained.
 */
#define CLAWT_WEB_WATCHER_NAME "clawtilla-web"

/* ── The application ─────────────────────────────────────────────── */

#define CLAWT_TYPE_WEB_APP (clawt_web_app_get_type())

G_DECLARE_FINAL_TYPE(ClawtWebApp, clawt_web_app, CLAWT, WEB_APP, GObject)

/**
 * clawt_web_app_new:
 * @client: (transfer none): a connected #ClawtClient
 *
 * Returns: (transfer full): the application state every handler shares
 */
ClawtWebApp *clawt_web_app_new(ClawtClient *client);

/**
 * clawt_web_app_get_client:
 * @self: a #ClawtWebApp
 *
 * Returns: (transfer none): the daemon connection
 */
ClawtClient *clawt_web_app_get_client(ClawtWebApp *self);

/**
 * clawt_web_app_set_landing_page:
 * @self: a #ClawtWebApp
 * @page: the page `/` sends a visitor to, on the first agent
 *
 * %CLAWT_PAGE_CHAT unless `--office` asked for %CLAWT_PAGE_OFFICE.
 */
void clawt_web_app_set_landing_page(ClawtWebApp *self, ClawtPage page);

/**
 * clawt_web_app_get_landing_page:
 * @self: a #ClawtWebApp
 *
 * Returns: the page `/` sends a visitor to
 */
ClawtPage clawt_web_app_get_landing_page(ClawtWebApp *self);

/**
 * clawt_web_app_request:
 * @self: a #ClawtWebApp
 * @kind: an IPC frame kind
 * @payload: (nullable) (transfer full): the request payload
 * @error: (out) (optional): return location for a #GError
 *
 * One request to the daemon.
 *
 * Returns: (transfer full) (nullable): the reply
 */
JsonNode *clawt_web_app_request(ClawtWebApp  *self,
                                const gchar  *kind,
                                JsonNode     *payload,
                                GError      **error);

/**
 * clawt_web_app_call:
 * @self: a #ClawtWebApp
 * @kind: an IPC frame kind
 * @payload: (nullable) (transfer full): the request payload
 *
 * A request whose failure is reported rather than handled, for the many
 * read paths where an empty section is the right thing to draw.
 *
 * Returns: (transfer full) (nullable): the reply, or %NULL
 */
JsonNode *clawt_web_app_call(ClawtWebApp *self,
                             const gchar *kind,
                             JsonNode    *payload);

/**
 * clawt_web_app_call_checked:
 * @self: a #ClawtWebApp
 * @kind: an IPC frame kind
 * @payload: (nullable) (transfer full): the request payload
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_web_app_call(), for a caller that acts on which failure it was.
 *
 * Returns: (transfer full) (nullable): the reply, or %NULL
 */
JsonNode *clawt_web_app_call_checked(ClawtWebApp  *self,
                                     const gchar  *kind,
                                     JsonNode     *payload,
                                     GError      **error);

/**
 * ClawtWebAnswerFunc:
 * @app: the app
 * @request: the request being answered
 * @reply: (nullable): the daemon's reply, or %NULL when it failed
 * @error: (nullable): why it failed
 * @data: (closure): what was passed with the function
 *
 * Draws the page for a clawt_web_app_call_deferred().
 *
 * Returns: (transfer full): the final response
 */
typedef HtmxResponse *(*ClawtWebAnswerFunc)(ClawtWebApp  *app,
                                            HtmxRequest  *request,
                                            JsonNode     *reply,
                                            const GError *error,
                                            gpointer      data);

/**
 * clawt_web_app_call_deferred:
 * @self: a #ClawtWebApp
 * @request: the request to answer
 * @kind: an IPC frame kind
 * @payload: (nullable) (transfer full): the request payload
 * @timeout_seconds: how long to wait for the daemon
 * @answer: (scope async): draws the page once it has answered
 * @data: (nullable) (transfer full): data for @answer
 * @destroy: (nullable): frees @data
 *
 * A request that may legitimately take minutes: a sign-in somebody has
 * to finish in another tab, an MCP app's call waiting on an approval.
 *
 * Nothing waits here.  The calls above iterate the loop until the reply
 * comes, so another page's wait that began first is underneath theirs
 * and cannot return before they do; for a call answered in milliseconds
 * that is nothing, and for a sign-in it held every such page until it
 * ended (VENTURE #1002).
 *
 * Returns: (transfer full): what the route handler returns
 */
HtmxResponse *clawt_web_app_call_deferred(ClawtWebApp        *self,
                                          HtmxRequest        *request,
                                          const gchar        *kind,
                                          JsonNode           *payload,
                                          guint               timeout_seconds,
                                          ClawtWebAnswerFunc  answer,
                                          gpointer            data,
                                          GDestroyNotify      destroy);

/**
 * clawt_web_app_notices:
 * @self: a #ClawtWebApp
 *
 * The daemon's notification list (`notice.list`), asked for when it is
 * not known -- any event that may move it marks it unknown -- and kept
 * until then.  Call it from a render, never from the event handler.
 *
 * Returns: (transfer none) (nullable): the reply's payload, or %NULL
 *   when the daemon did not answer
 */
JsonObject *clawt_web_app_notices(ClawtWebApp *self);

/**
 * clawt_web_app_notice_count:
 * @self: a #ClawtWebApp
 *
 * The number on the Alerts tab: unread conversations, decisions waiting,
 * Grok jobs needing attention and unread alerts, less the muted agents'
 * (clawt_notice_list_badge()) -- the same number every client shows.
 *
 * Returns: the count
 */
guint clawt_web_app_notice_count(ClawtWebApp *self);

/**
 * clawt_web_app_agent_muted:
 * @self: a #ClawtWebApp
 * @agent_id: (nullable): an agent
 *
 * Returns: whether the last notification list named @agent_id muted
 */
gboolean clawt_web_app_agent_muted(ClawtWebApp *self, const gchar *agent_id);

/**
 * clawt_web_app_notices_changed:
 * @self: a #ClawtWebApp
 *
 * Marks the list unknown, so the page drawn after one of its verbs shows
 * the result rather than racing the `notice.changed` event.
 */
void clawt_web_app_notices_changed(ClawtWebApp *self);

/**
 * clawt_web_app_connection_notice:
 * @self: a #ClawtWebApp
 *
 * What the page's banner should say about the daemon, or %NULL.
 *
 * Two persistent conditions and nothing else: this process has lost the
 * daemon and is trying to get it back, or the daemon is a different
 * version from this client.  Both were invisible -- auto-reconnect is
 * right, and silence while it happens is indistinguishable from a fleet
 * that has gone quiet; and `control.status` reported the version from
 * the day the frame existed with no graphical client ever sending it, so
 * a mismatch surfaced as an unrelated feature refusing to work.
 *
 * Reconnecting wins, because while the connection is down the version is
 * whatever it was before it went and telling somebody to update a daemon
 * they cannot reach is advice about the wrong problem.  The GTK banner
 * applies the same precedence.
 *
 * Returns: (transfer full) (nullable): the sentence, or %NULL
 */
gchar *clawt_web_app_connection_notice(ClawtWebApp *self);

/**
 * clawt_web_app_put_attachment:
 * @self: a #ClawtWebApp
 * @agent_id: whose exchange the file goes in
 * @name: the file's name
 * @bytes: its contents
 *
 * Sends one file to the daemon, in pieces when it is large
 * (clawt_client_put_attachment()).  A failure is in
 * clawt_web_app_last_error(), as after clawt_web_app_call().
 *
 * Returns: (transfer full) (nullable): `attachment.put`'s reply payload
 */
JsonNode *clawt_web_app_put_attachment(ClawtWebApp *self,
                                       const gchar *agent_id,
                                       const gchar *name,
                                       GBytes      *bytes);

/**
 * clawt_web_app_get_attachment:
 * @self: a #ClawtWebApp
 * @id: the daemon's id for the file
 * @name: (out) (optional) (transfer full) (nullable): its name
 *
 * Reads the daemon's copy of a file, in pieces when it is large.
 *
 * Returns: (transfer full) (nullable): the file, or %NULL
 */
GBytes *clawt_web_app_get_attachment(ClawtWebApp *self,
                                     const gchar *id,
                                     gchar      **name);

/**
 * clawt_web_app_last_error:
 * @self: a #ClawtWebApp
 *
 * Why the most recent clawt_web_app_call() returned %NULL.
 *
 * Valid only until the next call. Every clawt_web_app_call() frees this
 * and writes a new one, so anything that renders a page -- which makes
 * half a dozen calls of its own -- must copy the message *before* it
 * starts rather than pass this pointer along. Getting that wrong does
 * not read as a bug: the banner shows whatever string now lives at that
 * address, which the first time was a static one from an unrelated
 * table.
 *
 * Returns: (nullable): the message, owned by @self and freed by the next
 *   clawt_web_app_call()
 */
const gchar *clawt_web_app_last_error(ClawtWebApp *self);

/**
 * clawt_web_app_keep:
 * @self: a #ClawtWebApp
 * @data: (transfer full): a g_malloc()ed block
 *
 * Frees @data with @self.  For what a route is registered with: the
 * router borrows it and has no notify to free it by.
 *
 * Returns: (transfer none): @data
 */
gpointer clawt_web_app_keep(ClawtWebApp *self, gpointer data);

/**
 * clawt_web_app_last_refusal:
 * @self: a #ClawtWebApp
 *
 * What the last call left unwritten, if anything.
 *
 * Seven daemon handlers re-render the fleet's agent files, and any of
 * them can be refused for one agent while succeeding for the rest -- an
 * operator-typed `libreclaw:` block that redeclares a section clawtilla
 * renders itself is the ordinary cause.  The call succeeds; the agent it
 * names is still running against the config.yaml it already had.
 *
 * Owned by the app and freed by the next call, exactly like
 * clawt_web_app_last_error() -- so copy it before rendering anything.
 *
 * Returns: (nullable): the refusals as text, or %NULL
 */
const gchar *clawt_web_app_last_refusal(ClawtWebApp *self);

/**
 * clawt_web_app_unread:
 * @self: a #ClawtWebApp
 * @agent_id: (nullable): whose conversation
 *
 * How many messages have arrived from @agent_id since its conversation
 * was last opened.
 *
 * The counterpart of the transcript's "New messages" rule, and the two
 * never fire for the same message: a conversation on screen never
 * accrues a count whatever the scroll position -- that case is the
 * rule's -- and a conversation elsewhere accrues one.
 *
 * Session-scoped and in memory.  It knows nothing about what arrived
 * while nobody was connected.
 *
 * Returns: the count, 0 if there is none
 */
guint clawt_web_app_unread(ClawtWebApp *self, const gchar *agent_id);

/**
 * clawt_web_app_unread_total:
 * @self: a #ClawtWebApp
 *
 * Every agent's unread count added up, for the Chat tab.
 *
 * Returns: the total
 */
guint clawt_web_app_unread_total(ClawtWebApp *self);

/**
 * clawt_web_app_open_decisions:
 * @self: a #ClawtWebApp
 *
 * How many decisions are waiting on a person, across the whole fleet.
 *
 * The number the Work tab's badge carries.  Cached and invalidated by
 * any `decision.` event rather than counted from the stream, so a replay
 * that fell off the ring cannot leave it permanently wrong -- and asked
 * from a render rather than from the event handler.
 *
 * A daemon that did not answer gives 0 and leaves the count unknown, so
 * the next render asks again.
 *
 * Returns: the count
 */
guint clawt_web_app_open_decisions(ClawtWebApp *self);

/**
 * clawt_web_app_grok_attention:
 * @self: a #ClawtWebApp
 *
 * How many Grok jobs need somebody -- failed, unanswered, refused or
 * back with a question -- as the daemon counts them.  Cached and
 * invalidated by any `grok.` event, as the decision count is.
 *
 * Returns: the count
 */
guint clawt_web_app_grok_attention(ClawtWebApp *self);

/**
 * clawt_web_app_note_fleet:
 * @self: a #ClawtWebApp
 * @agents: (nullable): the `agents` array from an `agent.list` reply
 *
 * Learns which room is whose conversation, and forgets agents that have
 * gone.
 *
 * Called wherever the fleet is listed rather than from the event
 * handler: a request issued from there would run while a page render is
 * blocked inside its own request on the same context.
 */
void clawt_web_app_note_fleet(ClawtWebApp *self, JsonArray *agents,
                              JsonArray *rooms);

/**
 * clawt_web_app_note_connection_status:
 * @self: the app
 * @name: the saved connection's name
 * @status: (transfer full) (nullable): what a probe found, or %NULL to forget
 *
 * Remembers what one probe learned, so the connections page can draw it
 * on the next render rather than probing again to redraw the same row.
 */
void clawt_web_app_note_connection_status(ClawtWebApp           *self,
                                          const gchar           *name,
                                          ClawtConnectionStatus *status);

/**
 * clawt_web_app_connection_status:
 * @self: the app
 * @name: (nullable): a saved connection's name
 *
 * Returns: (transfer none) (nullable): what the last probe found, or
 *   %NULL if nobody has asked
 */
ClawtConnectionStatus *clawt_web_app_connection_status(ClawtWebApp *self,
                                                       const gchar *name);

/**
 * clawt_web_app_set_viewing:
 * @self: a #ClawtWebApp
 * @agent_id: (nullable): whose conversation is on screen, or %NULL
 *
 * Says which conversation is being read, and clears its count.
 *
 * Opening a conversation is the only thing that clears one.  Not
 * scrolling, not time passing: a counter that decays on its own is a
 * counter you stop trusting.
 */
void clawt_web_app_set_viewing(ClawtWebApp *self, const gchar *agent_id);

/**
 * clawt_web_app_set_viewing_chat:
 * @self: a #ClawtWebApp
 * @agent_id: (nullable): whose chat page is on screen, or %NULL
 * @peer: (nullable): whom that agent is talking to there; %NULL for the
 *   operator
 * @session: (nullable): the named session's room there; %NULL for none
 *
 * clawt_web_app_set_viewing() for a chat page, which shows one of an
 * agent's conversations and not always the operator's.  @agent_id is the
 * row that stays selected either way; only the conversation shown is
 * read, so its count is the one cleared and held at nothing.
 */
void clawt_web_app_set_viewing_chat(ClawtWebApp *self,
                                    const gchar *agent_id,
                                    const gchar *peer,
                                    const gchar *session);

/**
 * clawt_web_app_set_viewing_room:
 * @self: a #ClawtWebApp
 * @room_id: (nullable): the group room on screen, or %NULL for none
 *
 * Which sidebar entry is a room rather than an agent.  The two are
 * exclusive -- a room is a first-class entry, not one of a selected
 * agent's conversations -- so setting one clears the other.
 *
 * Opening it also clears its unread count, which is the only thing that
 * does: a counter that decays on its own is a counter you stop
 * trusting.
 */
void clawt_web_app_set_viewing_room(ClawtWebApp *self,
                                    const gchar *room_id);

/**
 * clawt_web_app_get_viewing_room:
 * @self: a #ClawtWebApp
 *
 * Returns: (nullable) (transfer none): the room on screen, or %NULL
 */
const gchar *clawt_web_app_get_viewing_room(ClawtWebApp *self);

/**
 * clawt_web_app_get_viewing:
 * @self: a #ClawtWebApp
 *
 * Returns: (nullable) (transfer none): the agent whose chat was last
 *   rendered, or %NULL
 */
const gchar *clawt_web_app_get_viewing(ClawtWebApp *self);

/**
 * clawt_web_app_switch:
 * @self: a #ClawtWebApp
 * @connection: (transfer none): the daemon to talk to instead
 * @error: (out) (optional): return location for a #GError
 *
 * Points this server at a different daemon.
 *
 * The new client is connected *before* the old one is dropped: a remote
 * daemon that is not running is the ordinary case here, and releasing
 * the working connection first would leave every open page connected to
 * nothing because of a typo in a port.
 *
 * Unlike the GTK client, where switching affects one window, this
 * affects every browser looking at this server -- there is one
 * connection here, not one per viewer. The page says so before it asks.
 *
 * Returns: %TRUE if the new daemon answered and is now in use
 */
gboolean clawt_web_app_switch(ClawtWebApp      *self,
                              ClawtConnection  *connection,
                              GError          **error);

/**
 * clawt_web_app_get_connection_name:
 * @self: a #ClawtWebApp
 *
 * Returns: (nullable): what the current daemon is called, if it came
 *   from a profile
 */
const gchar *clawt_web_app_get_connection_name(ClawtWebApp *self);

/**
 * clawt_web_app_set_connection:
 * @self: a #ClawtWebApp
 * @connection: (nullable): which daemon this process is serving
 *
 * The whole connection rather than a name, because the connection
 * banner has to say different things for a local daemon and one on
 * another machine, and a name cannot tell them apart.
 */
void clawt_web_app_set_connection(ClawtWebApp     *self,
                                  ClawtConnection *connection);

/**
 * clawt_web_app_add_stream:
 * @self: a #ClawtWebApp
 * @connection: (transfer none): a new SSE connection
 *
 * Registers a browser to be told when the fleet changes.
 *
 * The connection removes itself when it closes, which is the whole
 * reason HtmxSseConnection::closed had to exist: without it every tab
 * somebody shut left an entry here for the life of the process.
 */
void clawt_web_app_add_stream(ClawtWebApp       *self,
                              HtmxSseConnection *connection);

/**
 * clawt_web_app_stream_count:
 * @self: a #ClawtWebApp
 *
 * Returns: how many browsers are currently listening
 */
guint clawt_web_app_stream_count(ClawtWebApp *self);

/**
 * clawt_web_app_verify_settled:
 * @self: a #ClawtWebApp
 *
 * The Matrix verification cards that settled lately, decision id to the
 * `answer` the daemon settled each with ("" when it gave none), kept
 * from the `decision.settled` events as they arrive (VENTURE #716).  A
 * verification card lives in the daemon's memory only and is gone from
 * `decision.list` once it closes, so these events are the only place a
 * prompt can learn how one ended.  Bounded to the most recent few.
 *
 * Returns: (transfer none): the table
 */
GHashTable *clawt_web_app_verify_settled(ClawtWebApp *self);

/* ── Reading a reply ─────────────────────────────────────────────── */

/**
 * clawt_web_member:
 * @object: (nullable): a #JsonObject
 * @key: a member name
 * @fallback: (nullable): what to return when the member is absent
 *
 * A string member, or @fallback.
 *
 * Every reply from the daemon is read through this rather than through
 * json_object_get_string_member(), which criticals on a member that is
 * absent or is null -- and the daemon leaves a member out whenever it
 * does not apply, which for an optional field is most of the time.
 *
 * Returns: (nullable): the value, borrowed from @object
 */
const gchar *clawt_web_member(JsonObject  *object,
                              const gchar *key,
                              const gchar *fallback);

/**
 * clawt_web_member_int:
 * @object: (nullable): a #JsonObject
 * @key: a member name
 * @fallback: what to return when the member is absent
 *
 * Returns: the value, or @fallback
 */
gint64 clawt_web_member_int(JsonObject  *object,
                            const gchar *key,
                            gint64       fallback);

/**
 * clawt_web_member_bool:
 * @object: (nullable): a #JsonObject
 * @key: a member name
 * @fallback: what to return when the member is absent
 *
 * Returns: the value, or @fallback
 */
gboolean clawt_web_member_bool(JsonObject  *object,
                               const gchar *key,
                               gboolean     fallback);

/**
 * clawt_web_member_array:
 * @object: (nullable): a #JsonObject
 * @key: a member name
 *
 * Returns: (transfer none) (nullable): the array, or %NULL
 */
JsonArray *clawt_web_member_array(JsonObject  *object,
                                  const gchar *key);

/**
 * clawt_web_message_anchor:
 * @message_id: (nullable): a room message's id
 *
 * The element id a transcript gives a message, so a link can land on it
 * (`/r/<room>#msg-<id>`), e.g. from a Why? hop.
 *
 * Returns: (transfer full) (nullable): `msg-<id>`, or %NULL for an id
 *   with characters an id is not made of
 */
gchar *clawt_web_message_anchor(const gchar *message_id);

/**
 * clawt_web_member_object:
 * @object: (nullable): a #JsonObject
 * @key: a member name
 *
 * Returns: (transfer none) (nullable): the object, or %NULL
 */
JsonObject *clawt_web_member_object(JsonObject  *object,
                                    const gchar *key);

/**
 * clawt_web_root:
 * @reply: (nullable): a reply node
 *
 * Returns: (transfer none) (nullable): the reply's object
 */
JsonObject *clawt_web_root(JsonNode *reply);

/* ── Building a payload ──────────────────────────────────────────── */

/**
 * ClawtWebPayload:
 *
 * A JSON object under construction, for the many handlers that build a
 * two-or-three member payload and send it.
 */
typedef struct _ClawtWebPayload ClawtWebPayload;

ClawtWebPayload *clawt_web_payload_new(void);
void             clawt_web_payload_set(ClawtWebPayload *self,
                                       const gchar     *key,
                                       const gchar     *value);
void             clawt_web_payload_set_int(ClawtWebPayload *self,
                                           const gchar     *key,
                                           gint64           value);

/**
 * clawt_web_payload_set_int_field:
 * @self: a #ClawtWebPayload
 * @field: a number field of an integration's form
 * @text: (nullable): what was posted for it
 * @error: (out) (optional): why it was refused
 *
 * clawt_integration_field_add_int() on a payload: an empty box is the
 * default, not 0.
 *
 * Returns: %FALSE with @error set when @text is not a whole number
 */
gboolean clawt_web_payload_set_int_field(ClawtWebPayload             *self,
                                         const ClawtIntegrationField *field,
                                         const gchar                 *text,
                                         GError                     **error);

/**
 * clawt_web_payload_set_secrets:
 * @self: a #ClawtWebPayload
 * @secrets: an integration form's references, from
 *   clawt_integration_field_add_secret()
 *
 * clawt_integration_secrets_write() on a payload: every one of them, once.
 */
void             clawt_web_payload_set_secrets(ClawtWebPayload *self,
                                               JsonArray       *secrets);
void             clawt_web_payload_set_bool(ClawtWebPayload *self,
                                            const gchar     *key,
                                            gboolean         value);
void             clawt_web_payload_set_list(ClawtWebPayload    *self,
                                            const gchar        *key,
                                            const gchar *const *values);

/**
 * clawt_web_payload_take:
 * @self: (transfer full): a #ClawtWebPayload
 *
 * Finishes the object and releases the builder.
 *
 * Returns: (transfer full): the finished node
 */
JsonNode *clawt_web_payload_take(ClawtWebPayload *self);

/**
 * clawt_web_payload_free:
 * @self: (transfer full) (nullable): a #ClawtWebPayload
 *
 * Discards a payload that was never sent.
 */
void clawt_web_payload_free(ClawtWebPayload *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtWebPayload, clawt_web_payload_free)

G_END_DECLS
