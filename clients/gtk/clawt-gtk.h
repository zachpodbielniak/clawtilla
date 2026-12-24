/*
 * clawt-gtk.h - Shared declarations for the GTK client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The widgets are built in C rather than from .ui files.  Two reasons:
 * everything here is driven by data that arrives over the socket, so the
 * interesting part is the binding rather than the layout; and a compiler
 * catches a mistake in this file, where a typo in a .ui file becomes a
 * warning at runtime that a person has to be looking to notice.
 */

#pragma once

#include <adwaita.h>
#include <clawtilla.h>
#include <gtk/gtk.h>

G_BEGIN_DECLS

#define CLAWT_TYPE_WINDOW (clawt_window_get_type())

G_DECLARE_FINAL_TYPE(ClawtWindow, clawt_window, CLAWT, WINDOW,
                     AdwApplicationWindow)

/**
 * clawt_window_new:
 * @app: the application
 * @client: (transfer none): the daemon connection
 * @connection: (nullable): the profile @client was built from
 *
 * @connection is what the window shows in its header bar and switches
 * away from.  It is passed in rather than derived, because a #ClawtClient
 * knows a host and a port and not the name a person gave that machine --
 * and two answers to "which daemon is this" is exactly how a window ends
 * up acting on one and labelled with another.
 *
 * Returns: (transfer none): the window
 */
ClawtWindow *clawt_window_new(AdwApplication  *app,
                              ClawtClient     *client,
                              ClawtConnection *connection);

/**
 * clawt_window_set_remembered:
 * @self: a #ClawtWindow
 * @remembered: whether the window's connection was chosen from the
 *   last-connection file (clawt_connection_choose()'s @from_last)
 *
 * Tells the window its daemon was the one this client was last on
 * rather than one named on the command line.  While that daemon has
 * never answered, the banner says so and offers Use Local beside the
 * connections (clawt_connection_offer_local()).  Any switch clears it.
 */
void clawt_window_set_remembered(ClawtWindow *self, gboolean remembered);

/**
 * clawt_window_toast:
 * @self: a #ClawtWindow
 * @text: what to say
 *
 * Shows a transient message.
 *
 * Used for anything the daemon refused.  A dialog for every refusal would
 * mean dismissing one before reading the next; a toast lets the work
 * carry on.
 */
void clawt_window_toast(ClawtWindow *self, const gchar *text);

/**
 * clawt_window_open_target:
 * @self: a #ClawtWindow
 * @text: what `--open` or a `clawtilla:` link named
 *
 * Opens the agent's chat, the peer conversation or the group room
 * @text names, after clawt_open_target_normalize() and a check against
 * the daemon's `agent.list` and `room.list`.  A target that does not
 * exist is a toast naming it, never a crash or an empty pane; one that
 * arrives before the daemon answers is held and opened on the first
 * connection.
 */
void clawt_window_open_target(ClawtWindow *self, const gchar *text);

/**
 * clawt_window_request:
 * @self: a #ClawtWindow
 * @kind: the request kind
 * @payload: (transfer full) (nullable): the request body
 *
 * Sends a request and shows any failure as a toast.
 *
 * Returns: (transfer full) (nullable): the reply payload, or %NULL
 */
JsonNode *clawt_window_request(ClawtWindow *self, const gchar *kind,
                               JsonNode *payload);

/**
 * clawt_window_request_quiet:
 * @self: a #ClawtWindow
 * @kind: the request kind
 * @payload: (transfer full) (nullable): the request body
 *
 * Sends a request and shows no toast when it fails.  For loads a view
 * makes by itself -- on opening a chat, on choosing an agent -- whose
 * failure the view already says in place (an agent without memories
 * answers "memories.enabled is off" every time it is chosen; a toast
 * for that each time is noise, not news).
 *
 * Returns: (transfer full) (nullable): the reply payload, or %NULL
 */
JsonNode *clawt_window_request_quiet(ClawtWindow *self, const gchar *kind,
                                     JsonNode *payload);

/**
 * clawt_json_string:
 * @object: (nullable): a JSON object
 * @key: the member to read
 * @fallback: (nullable): what to return if it is absent or not a string
 *
 * Returns: (transfer none) (nullable): the value, or @fallback
 */
const gchar *clawt_json_string(JsonObject   *object,
                               const gchar  *key,
                               const gchar  *fallback);

/**
 * clawt_json_int:
 * @object: (nullable): a JSON object
 * @key: the member to read
 * @fallback: what to return if it is absent or not a number
 *
 * The integer twin of clawt_json_string(), for the same reason: a
 * client that calls json_object_get_int_member() on a member an older
 * daemon does not send aborts, and a missing field is an ordinary thing
 * to meet across a version boundary.
 *
 * Returns: the value, or @fallback
 */
gint64 clawt_json_int(JsonObject  *object,
                      const gchar *key,
                      gint64       fallback);

/**
 * clawt_json_boolean:
 * @object: (nullable): a JSON object
 * @key: the member to read
 * @fallback: what to return if it is absent or not a boolean
 *
 * The third of the set, and guarded for the same reason: a daemon older
 * than this client does not send the member at all, and reading it
 * unguarded aborts rather than returning anything.
 *
 * Returns: the value, or @fallback
 */
gboolean clawt_json_boolean(JsonObject  *object,
                            const gchar *key,
                            gboolean     fallback);

/**
 * clawt_payload_of:
 * @reply: a reply frame
 *
 * Returns: (transfer none) (nullable): the payload object
 */
JsonObject *clawt_payload_of(JsonNode *reply);

/**
 * clawt_build_payload:
 * @first_key: first member name, then its value, then more pairs, then %NULL
 *
 * Builds a flat string payload.
 *
 * Returns: (transfer full): the payload
 */
JsonNode *clawt_build_payload(const gchar *first_key, ...) G_GNUC_NULL_TERMINATED;

/**
 * CLAWT_AVATAR_DECODE_SIZE:
 *
 * The pixel size a profile picture is decoded at, once, regardless of
 * which of the three faces (sidebar, transcript, inspector) asks for it.
 *
 * A single size larger than any of the three slots means the texture
 * clawt_gtk_avatar_texture() caches is decoded once per agent rather
 * than once per slot, and GTK scaling a 128px texture down to a 32px
 * avatar costs nothing next to decoding a multi-megapixel JPEG into
 * that same slot -- the trap CLAUDE.md already records for a
 * `GtkPicture` with no maximum size, and the one the previous
 * `gdk_texture_new_from_filename()` call fell into at full resolution.
 */
#define CLAWT_AVATAR_DECODE_SIZE 128

/**
 * CLAWT_AVATAR_PREVIEW_SIZE:
 *
 * The pixel size a profile picture is decoded at when somebody clicks
 * one to look at it properly.
 *
 * A separate number from %CLAWT_AVATAR_DECODE_SIZE, and deliberately
 * not just a larger value for both: the cached texture is drawn at 24
 * to 48 pixels several dozen times a redraw, and decoding every agent's
 * picture at preview size to serve a face nobody has clicked would pay
 * the whole cost on the common path for the rare one.
 *
 * Bounded rather than "full resolution" for the reason the constant
 * above records -- #GtkPicture takes its natural size from its
 * paintable and GTK has no maximum size -- but far enough above any
 * plausible preview window that the picture is not what runs out of
 * detail first, including on a HiDPI screen.
 */
#define CLAWT_AVATAR_PREVIEW_SIZE 1024

/**
 * CLAWT_SCREEN_DECODE_WIDTH:
 *
 * The width a screen frame is decoded at before it becomes a texture.
 *
 * The same trap as %CLAWT_AVATAR_DECODE_SIZE and a worse one: GTK has no
 * maximum size, a size request is a floor, and #GtkPicture takes its
 * natural size from its paintable -- so a full-resolution decode into a
 * preview panel costs the memory of the whole framebuffer. An avatar
 * pays that once per agent; a frame arrives once a second.
 *
 * Wider than any panel it is drawn in on purpose, so the picture stays
 * legible when somebody widens the window, and a good deal narrower than
 * a 4K guest.
 */
#define CLAWT_SCREEN_DECODE_WIDTH 1280

/**
 * CLAWT_GTK_WATCHER_NAME:
 *
 * What this client calls itself when it subscribes to a screen.
 *
 * A watch is keyed by name so that asking twice does not count twice,
 * and so that letting go stops this client's watch rather than
 * somebody else's -- a browser looking at the same agent keeps its own.
 * The name is shown to nobody; it is the key.
 */
#define CLAWT_GTK_WATCHER_NAME "clawtilla-gtk"

/**
 * clawt_gtk_avatar_texture:
 * @client: the daemon connection
 * @agent_id: the agent to fetch a picture for
 *
 * This agent's profile picture, decoded once and cached by id on
 * @client: an id names an agent of one fleet, so two connections never
 * share an answer.
 *
 * Fetches `agent.avatar` and decodes the reply through
 * gdk_pixbuf_new_from_stream_at_scale() to %CLAWT_AVATAR_DECODE_SIZE,
 * then gdk_memory_texture_new() -- never gdk_texture_new_from_filename(),
 * which only ever worked when the client and the daemon shared a
 * filesystem.
 *
 * A miss the daemon confirmed (no picture, or bytes that will not
 * decode) is cached too, as "nothing to draw", so a face-less agent costs
 * one request per session rather than one per redraw. A request that got
 * no answer is not, and is made again at the next redraw. Call
 * clawt_gtk_avatar_invalidate() when the agent's own `agent.changed`
 * arrives, since that is the only signal that the cached answer might
 * now be wrong.
 *
 * Returns: (transfer full) (nullable): a texture, or %NULL if this
 *   agent has no picture to show
 */
GdkTexture *clawt_gtk_avatar_texture(ClawtClient *client,
                                     const gchar *agent_id);

/**
 * clawt_gtk_avatar_invalidate:
 * @client: (nullable): the connection the answer came down
 * @agent_id: (nullable): the agent whose cached picture is stale, or
 *   %NULL to drop every entry
 *
 * Forgets a cached answer from clawt_gtk_avatar_texture(), so the next
 * call fetches again rather than repeating a texture -- or a "no
 * picture" -- that `agent.avatar_set` or `agent.avatar_clear` has since
 * made wrong.
 */
void clawt_gtk_avatar_invalidate(ClawtClient *client, const gchar *agent_id);

/**
 * clawt_gtk_avatar_preview_texture:
 * @client: the daemon connection
 * @agent_id: the agent to fetch a picture for
 *
 * The same picture at %CLAWT_AVATAR_PREVIEW_SIZE, for the window a
 * click on a face opens.
 *
 * Deliberately *not* cached.  Two reasons, and the second is the one
 * that matters: a preview-sized texture per agent would sit in memory
 * for the life of the client to serve a window somebody opened once,
 * and a click is the one moment where a fresh fetch is both affordable
 * and correct -- the cached row texture can be a picture the agent has
 * since replaced, and nothing invalidates it until `agent.changed`
 * arrives.
 *
 * Returns: (transfer full) (nullable): a texture, or %NULL if this
 *   agent has no picture to show
 */
GdkTexture *clawt_gtk_avatar_preview_texture(ClawtClient *client,
                                             const gchar *agent_id);

/**
 * clawt_gtk_qr_texture:
 * @text: what the code should carry
 * @scale: pixels per module
 * @error: (out) (optional): return location for a #GError
 *
 * A QR code for @text, drawn from clawt_qr_encode()'s module matrix at
 * @scale pixels a module with the quiet zone included, black on white.
 *
 * Drawn at the size it will be shown rather than at one pixel a module
 * and scaled up: #GtkPicture filters linearly, and a blurred module edge
 * is what makes a phone camera give up on a code shown on a screen.
 *
 * Returns: (transfer full) (nullable): the texture, or %NULL with the
 *   library's error -- %CLAWT_ERROR_NOT_SUPPORTED in a build without
 *   libqrencode
 */
GdkTexture *clawt_gtk_qr_texture(const gchar  *text,
                                 guint         scale,
                                 GError      **error);

/**
 * clawt_gtk_build_avatar:
 * @client: the daemon connection
 * @name: the sender's name, for the derived initials and as the
 *   accessible label
 * @agent_id: (nullable): whose picture to look up, or %NULL to derive a
 *   face from @name alone (the Flow tab, which draws several senders)
 * @has_avatar: whether `agent.avatar` has anything for @agent_id -- from
 *   `agent.list`/`agent.show`'s own field, so this never has to ask just
 *   to find out there was nothing to ask for
 * @color: (nullable): `agents.color`, checked here through
 *   clawt_color_ink() before it reaches a stylesheet
 * @size: the avatar's diameter, in pixels
 *
 * One face, drawn the same way in the sidebar, the transcript and the
 * inspector -- the two row builders this codebase already had to
 * delete into one apply here too: three copies of this decision would
 * drift the moment one of them learned about pictures and the others
 * did not, which is exactly the bug this replaces.
 *
 * Resolution order: @agent_id's picture when @has_avatar says there is
 * one and it decodes, then clawt_avatar_color() -- @color when
 * clawt_color_ink() accepts it, otherwise the tone every client derives
 * from @agent_id (or @name, without one).  Never #AdwAvatar's own colour,
 * which hashes whatever text it was handed.
 *
 * Returns: (transfer full): a new, unparented #AdwAvatar
 */
GtkWidget *clawt_gtk_build_avatar(ClawtClient  *client,
                                  const gchar  *name,
                                  const gchar  *agent_id,
                                  gboolean      has_avatar,
                                  const gchar  *color,
                                  gint          size);

/**
 * clawt_gtk_build_avatar_from:
 * @texture: (nullable): the agent's picture, or %NULL for its face or
 *   initials
 *
 * The same, for a caller that has asked for the picture already with
 * clawt_gtk_avatar_texture() -- the transcript does, because asking waits
 * and it has to look at what is on screen again afterwards.  This one
 * never waits.
 *
 * Returns: (transfer floating): the avatar
 */
GtkWidget *clawt_gtk_build_avatar_from(GdkTexture   *texture,
                                       const gchar  *name,
                                       const gchar  *agent_id,
                                       const gchar  *color,
                                       gint          size);

/**
 * clawt_gtk_combo_row_new:
 *
 * An #AdwComboRow whose popover shows every choice whole.
 *
 * #AdwComboRow's own popover cuts a long choice short with an ellipsis,
 * so "From whoever handed out the work" and the other sentences a
 * setting's choices are written as read as "From whoever handed ..." in
 * the very list that exists to tell them apart.  The popover's items
 * wrap instead, at a measure wide enough for a short sentence on one
 * line, and keep the checkmark on the selected one.  The row itself
 * still ellipsizes its current value, which the subtitle explains.
 *
 * Every combo row in the client is made here, so the next one is too.
 * The model may be a #GtkStringList or anything the row's expression
 * can turn into a string.
 *
 * Returns: (transfer floating): a new #AdwComboRow
 */
GtkWidget *clawt_gtk_combo_row_new(void);

/**
 * clawt_gtk_value_row_new:
 * @title: the row's title
 * @values: (array zero-terminated=1): what each entry saves
 * @labels: (array zero-terminated=1) (nullable): what each entry reads,
 *   or %NULL to show @values
 * @current: (nullable): the value set now
 *
 * A combo row that shows words and saves values (0.51.3).  A @current
 * that is not among @values -- set by hand in the YAML -- joins the list
 * as its own entry, so a save that did not touch the row cannot replace
 * it with the first one.
 *
 * Returns: (transfer full): the row
 */
GtkWidget *clawt_gtk_value_row_new(const gchar        *title,
                                   const gchar *const *values,
                                   const gchar *const *labels,
                                   const gchar        *current);

/**
 * clawt_gtk_value_row_get:
 * @row: a row from clawt_gtk_value_row_new()
 *
 * Returns: (transfer none) (nullable): the selected entry's value
 */
const gchar *clawt_gtk_value_row_get(GtkWidget *row);

/**
 * clawt_gtk_effort_row_new:
 * @current: (nullable): model.effort now
 *
 * Returns: (transfer full): the effort row, from clawt_effort_count()
 */
GtkWidget *clawt_gtk_effort_row_new(const gchar *current);

/**
 * clawt_gtk_resolution_row_new:
 * @current: (nullable): the size now
 *
 * Returns: (transfer full): a screen-size row, from
 *   clawt_resolution_count()
 */
GtkWidget *clawt_gtk_resolution_row_new(const gchar *current);

/**
 * clawt_gtk_review_by_row_new:
 * @agents: (array zero-terminated=1) (nullable): every agent id
 * @project: %TRUE on a project's page
 * @current: (nullable): review_by now
 *
 * Returns: (transfer full): the reviewer row: clawt_review_by_count()'s
 *   fixed choices, then each agent
 */
GtkWidget *clawt_gtk_review_by_row_new(const gchar *const *agents,
                                       gboolean            project,
                                       const gchar        *current);

G_END_DECLS
