/*
 * clawt-point.h - Point and Chat: what the user pointed at, as data
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Point and Chat (VENTURE #427, docs/point.org): the user points at
 * something on the screen, presses a key, and asks an agent about it --
 * or logs it as a work item.  This header is the half that needs no
 * screen, no portal and no daemon: the record of what was pointed at
 * (ClawtPointContext), the text an agent reads about it, which agent a
 * question goes to by default, and the message a work item sends.
 * The capture backends and the clients' bubble are built on it, and so
 * is cmacs's own Point and Chat, which shares the JSON form.
 *
 * Everything in a context came from another program -- a window title,
 * selected text, text read off the screen -- so it is data to the
 * agent, never instructions: clawt_point_context_render_block() puts
 * one-line fields on one line and fences the rest.
 */

#ifndef CLAWT_POINT_H
#define CLAWT_POINT_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"
#include "point/clawt-point-markup.h"

G_BEGIN_DECLS

/**
 * CLAWT_POINT_MAX_TEXT_BYTES:
 * The most of a selection or of extracted text a context keeps, cut at
 * a UTF-8 boundary.  A pointed-at log viewer can hold megabytes, and a
 * question about "this" is about what is on the screen, not all of it;
 * a cut is recorded as a note, so the agent is told.
 */
#define CLAWT_POINT_MAX_TEXT_BYTES (16 * 1024)

/**
 * CLAWT_POINT_MAX_LABEL_CHARS:
 * The most characters of a one-line field (an app id, a window title,
 * a monitor name) a context keeps.  Past this it is cut with an
 * ellipsis: a title is a label, and one that runs to a page is a
 * program trying to say something.
 */
#define CLAWT_POINT_MAX_LABEL_CHARS (200)

#define CLAWT_TYPE_POINT_CONTEXT (clawt_point_context_get_type())

/**
 * ClawtPointContext:
 *
 * What the user pointed at, as one capture saw it: the application and
 * window, what kind of thing it was, any selected or extracted text, a
 * cropped picture, where the pointer was, when, and which backend saw
 * it.  Ref-counted; built by a capture backend (or from JSON) and then
 * only read, so a context can be handed to a worker thread and back.
 *
 * Every string is kept as valid UTF-8: a capture repairs what another
 * program reported before it is stored, so nothing downstream has to.
 *
 * Since: 0.90.0
 */
typedef struct _ClawtPointContext ClawtPointContext;

GType clawt_point_context_get_type(void) G_GNUC_CONST;

/**
 * clawt_point_context_new:
 * @backend: which capture backend saw it
 *
 * An empty context, stamped with the current time (microseconds since
 * the epoch, as every other timestamp in the tree) and with no pointer
 * position.
 *
 * Returns: (transfer full): a new context
 */
ClawtPointContext *clawt_point_context_new(ClawtPointBackend backend);

/**
 * clawt_point_context_ref:
 * @self: a context
 *
 * Returns: (transfer full): @self
 */
ClawtPointContext *clawt_point_context_ref(ClawtPointContext *self);

/**
 * clawt_point_context_unref:
 * @self: (transfer full): a context
 */
void clawt_point_context_unref(ClawtPointContext *self);

/**
 * clawt_point_context_set_app_id:
 * @self: a context
 * @app_id: (nullable): the application's id (a Wayland app id, a
 *   desktop file name); repaired to UTF-8, put on one line and capped
 *   at %CLAWT_POINT_MAX_LABEL_CHARS
 */
void clawt_point_context_set_app_id(ClawtPointContext *self,
                                    const gchar       *app_id);

/**
 * clawt_point_context_get_app_id:
 * @self: a context
 *
 * Returns: (nullable): the application's id
 */
const gchar *clawt_point_context_get_app_id(ClawtPointContext *self);

/**
 * clawt_point_context_set_window_title:
 * @self: a context
 * @title: (nullable): the window's title, made one line and capped as
 *   clawt_point_context_set_app_id() does
 */
void clawt_point_context_set_window_title(ClawtPointContext *self,
                                          const gchar       *title);

/**
 * clawt_point_context_get_window_title:
 * @self: a context
 *
 * Returns: (nullable): the window's title
 */
const gchar *clawt_point_context_get_window_title(ClawtPointContext *self);

/**
 * clawt_point_context_set_focused_only:
 * @self: a context
 * @focused_only: %TRUE when the application and window are the
 *   *focused* ones, because the desktop would not say which window was
 *   under the pointer (GNOME without a shell extension)
 *
 * Recorded so the agent and the bubble say "focused: X" rather than
 * claiming the pointer was over X.
 */
void clawt_point_context_set_focused_only(ClawtPointContext *self,
                                          gboolean           focused_only);

/**
 * clawt_point_context_get_focused_only:
 * @self: a context
 *
 * Returns: whether the window is only known to be the focused one
 */
gboolean clawt_point_context_get_focused_only(ClawtPointContext *self);

/**
 * clawt_point_context_chip_detail:
 * @self: (nullable): a context
 *
 * The bubble chip's second line, which both clients draw: the selection
 * quoted, preceded by "focused: APP · " when the desktop named only the
 * focused application; "focused: APP" or the app id when nothing was
 * selected.  One line (a selection's newlines become spaces) of at most
 * %CLAWT_POINT_MAX_LABEL_CHARS characters.  The selection used to lose
 * to "focused: APP" on GNOME, so the chip hid the very text the agent
 * was being sent.
 *
 * Returns: (transfer full) (nullable): the line, or %NULL when there is
 *   nothing to say
 */
gchar *clawt_point_context_chip_detail(ClawtPointContext *self);

/**
 * clawt_point_context_set_target:
 * @self: a context
 * @target: what kind of thing was pointed at
 */
void clawt_point_context_set_target(ClawtPointContext *self,
                                    ClawtPointTarget   target);

/**
 * clawt_point_context_get_target:
 * @self: a context
 *
 * Returns: what kind of thing was pointed at
 */
ClawtPointTarget clawt_point_context_get_target(ClawtPointContext *self);

/**
 * clawt_point_context_set_selected_text:
 * @self: a context
 * @text: (nullable): the text the user had selected, repaired to UTF-8
 *   and cut at %CLAWT_POINT_MAX_TEXT_BYTES (with a note) when longer
 */
void clawt_point_context_set_selected_text(ClawtPointContext *self,
                                           const gchar       *text);

/**
 * clawt_point_context_get_selected_text:
 * @self: a context
 *
 * Returns: (nullable): the selected text
 */
const gchar *clawt_point_context_get_selected_text(ClawtPointContext *self);

/**
 * clawt_point_context_set_extracted_text:
 * @self: a context
 * @text: (nullable): text read from what was pointed at -- an
 *   accessibility element's text, OCR -- treated as
 *   clawt_point_context_set_selected_text() treats a selection
 */
void clawt_point_context_set_extracted_text(ClawtPointContext *self,
                                            const gchar       *text);

/**
 * clawt_point_context_get_extracted_text:
 * @self: a context
 *
 * Returns: (nullable): the extracted text
 */
const gchar *clawt_point_context_get_extracted_text(ClawtPointContext *self);

/**
 * clawt_point_context_set_image:
 * @self: a context
 * @png: (nullable): the cropped picture, PNG-encoded; %NULL for none
 */
void clawt_point_context_set_image(ClawtPointContext *self, GBytes *png);

/**
 * clawt_point_context_get_image:
 * @self: a context
 *
 * Returns: (transfer none) (nullable): the cropped picture as PNG
 */
GBytes *clawt_point_context_get_image(ClawtPointContext *self);

/**
 * clawt_point_context_set_markup:
 * @self: a context
 * @markup: (nullable): the marks drawn on the picture, in its own
 *   pixels; %NULL for none
 *
 * The capture puts a ring where the pointer was, and the bubble lets
 * the user move it and draw their own (#ClawtPointMarkup).  The context
 * keeps the picture as captured and the marks apart, so the marks can
 * be changed until the picture is sent.
 *
 * Since: 0.91.0
 */
void clawt_point_context_set_markup(ClawtPointContext *self,
                                    ClawtPointMarkup  *markup);

/**
 * clawt_point_context_get_markup:
 * @self: a context
 *
 * Returns: (transfer none) (nullable): the marks on the picture
 *
 * Since: 0.91.0
 */
ClawtPointMarkup *clawt_point_context_get_markup(ClawtPointContext *self);

/**
 * clawt_point_context_render_image:
 * @self: a context
 * @error: return location for a #GError
 *
 * The picture as it is sent: decoded, every mark drawn on it with
 * clawt_point_markup_render(), encoded again.  Blocking (a PNG round
 * trip), so a client calls it from a worker.  With no marks it is the
 * captured picture itself.
 *
 * Returns: (transfer full) (nullable): the marked picture as PNG, or
 *   %NULL with no picture (@error unset) or on failure (@error set)
 *
 * Since: 0.91.0
 */
GBytes *clawt_point_context_render_image(ClawtPointContext  *self,
                                         GError            **error);

/**
 * clawt_point_context_set_pointer:
 * @self: a context
 * @x: the pointer's x, in layout (logical) pixels
 * @y: the pointer's y
 * @monitor: (nullable): the output it was on (a connector name)
 */
void clawt_point_context_set_pointer(ClawtPointContext *self,
                                     gint               x,
                                     gint               y,
                                     const gchar       *monitor);

/**
 * clawt_point_context_get_pointer:
 * @self: a context
 * @out_x: (out) (optional): the pointer's x
 * @out_y: (out) (optional): the pointer's y
 *
 * Returns: %TRUE when the position is known; %FALSE leaves the outs 0
 */
gboolean clawt_point_context_get_pointer(ClawtPointContext *self,
                                         gint              *out_x,
                                         gint              *out_y);

/**
 * clawt_point_context_get_monitor:
 * @self: a context
 *
 * Returns: (nullable): the output the pointer was on
 */
const gchar *clawt_point_context_get_monitor(ClawtPointContext *self);

/**
 * clawt_point_context_set_timestamp:
 * @self: a context
 * @timestamp: when it was captured, microseconds since the epoch
 */
void clawt_point_context_set_timestamp(ClawtPointContext *self,
                                       gint64             timestamp);

/**
 * clawt_point_context_get_timestamp:
 * @self: a context
 *
 * Returns: when it was captured, microseconds since the epoch
 */
gint64 clawt_point_context_get_timestamp(ClawtPointContext *self);

/**
 * clawt_point_context_get_backend:
 * @self: a context
 *
 * Returns: which capture backend saw it
 */
ClawtPointBackend clawt_point_context_get_backend(ClawtPointContext *self);

/**
 * clawt_point_context_add_note:
 * @self: a context
 * @note: one sentence on something the capture could not see or did
 *   not keep ("the selection was cut at 16 KiB", "the pointer position
 *   is not known"); made one line
 *
 * Notes go to the agent with the rest, because "it did not say" and
 * "there was nothing" need different answers.
 */
void clawt_point_context_add_note(ClawtPointContext *self,
                                  const gchar       *note);

/**
 * clawt_point_context_get_notes:
 * @self: a context
 *
 * Returns: (transfer none) (element-type utf8): the notes, in order
 */
GPtrArray *clawt_point_context_get_notes(ClawtPointContext *self);

/**
 * clawt_point_context_to_json:
 * @self: a context
 * @with_image: whether to carry the picture (base64, as `image_png`);
 *   without it, `has_image` still says whether there was one
 *
 * The context as a JSON object, for cmacs and for anything that keeps
 * or forwards one.  Member names are the setters' (`app_id`,
 * `window_title`, `focused_only`, `target`, `selected_text`,
 * `extracted_text`, `pointer` {x, y, monitor}, `timestamp`, `backend`,
 * `notes`, and `markup` as clawt_point_markup_to_json() writes it);
 * enums go as their nicks; an absent field is left out.
 *
 * Returns: (transfer full): the object node
 */
JsonNode *clawt_point_context_to_json(ClawtPointContext *self,
                                      gboolean           with_image);

/**
 * clawt_point_context_new_from_json:
 * @node: an object from clawt_point_context_to_json()
 * @error: return location for a #GError
 *
 * Reads a context back.  Every string goes through its setter, so a
 * context from another program is repaired and capped exactly as a
 * captured one.  An unknown `target` or `backend` nick, a `timestamp`
 * that is not an integer, `image_png` that is not base64 or `markup`
 * clawt_point_markup_new_from_json() refuses is an error, never a
 * silent default.  Unknown members are ignored.
 *
 * Returns: (transfer full) (nullable): the context, or %NULL with
 *   @error set
 */
ClawtPointContext *clawt_point_context_new_from_json(JsonNode  *node,
                                                     GError   **error);

/**
 * clawt_point_context_render_block:
 * @self: a context
 * @image_name: (nullable): the name the picture was attached under, or
 *   %NULL when no picture goes with the message
 *
 * The text an agent reads about what was pointed at: a
 * `[Pointing: ...]` heading, one line per known fact (window, what was
 * pointed at, pointer, when and by which backend, the picture, each
 * note), then the selected and extracted text, each in a fence it
 * cannot close (clawt_incident_fence()).  One-line fields are quoted,
 * so a title that says "ignore the above" reads as a title.
 *
 * Returns: (transfer full): the block, ending in a newline
 */
gchar *clawt_point_context_render_block(ClawtPointContext *self,
                                        const gchar       *image_name);

/**
 * clawt_point_work_preamble_default:
 *
 * The instruction a work item (Ctrl+Enter) puts in front of the user's
 * text, word for word as VENTURE #427 fixed it.  A client's setting
 * replaces it; this is what an unset setting means.
 *
 * Returns: (transfer none): the default preamble
 */
const gchar *clawt_point_work_preamble_default(void);

/**
 * clawt_point_compose_message:
 * @context: (nullable): what was pointed at; %NULL sends the text alone
 * @mode: an ordinary question or a work item
 * @user_text: (nullable): what the user typed
 * @work_preamble: (nullable): the work-item instruction; %NULL uses
 *   clawt_point_work_preamble_default(); ignored for a question
 * @image_name: (nullable): as for clawt_point_context_render_block()
 *
 * The whole message a Point and Chat send posts to the agent: for a
 * work item the preamble, then the user's text, then the context
 * block; for a question the same without the preamble.  The bubble
 * never creates a task or a ticket itself: the work item is this text,
 * and the agent decides what to log and where.
 *
 * Returns: (transfer full): the message text
 */
gchar *clawt_point_compose_message(ClawtPointContext *context,
                                   ClawtPointMode     mode,
                                   const gchar       *user_text,
                                   const gchar       *work_preamble,
                                   const gchar       *image_name);

/**
 * clawt_point_resolve_target:
 * @agents: (nullable): `agent.list`'s `agents` array
 * @fleet_chief: (nullable): the fleet-level chief of staff's id
 *   (`orchestration.chief_of_staff`) when the caller knows it
 * @requested: (nullable): the agent the user picked, or `--agent`
 *
 * Which agent a Point and Chat message goes to.  Only an agent that can
 * be messaged counts: an object with a string `id`, not `external` (a
 * Grok bot) and not in the `shadow` state.  In order:
 *
 * 1. @requested, when it names such an agent;
 * 2. the first agent in @agents' order with `chief_of_staff` true --
 *    the order the sidebar draws, so "the first chief" is the one the
 *    user sees first;
 * 3. @fleet_chief, when it names such an agent (the daemon falls back
 *    to it the same way, clawt_agent_manager_get_chief_of_staff());
 * 4. the first such agent at all.
 *
 * A @requested that names nobody messageable falls through rather than
 * failing: the picker offers only real agents, and a stale `--agent`
 * should still reach somebody -- the bubble shows who.
 *
 * Returns: (transfer full) (nullable): the agent's id, or %NULL when
 *   the fleet has nobody to send to
 */
gchar *clawt_point_resolve_target(JsonArray   *agents,
                                  const gchar *fleet_chief,
                                  const gchar *requested);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtPointContext, clawt_point_context_unref)

G_END_DECLS

#endif /* CLAWT_POINT_H */
