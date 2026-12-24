/*
 * clawt-point-settings.h - Point and Chat's settings, on this machine
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What Point and Chat may capture and send describes this machine's
 * screen, not the fleet: a laptop pointing at a remote daemon keeps its
 * own deny list.  So the settings live in the client's config
 * directory ($XDG_CONFIG_HOME/clawtilla/point.yaml), beside
 * connections.yaml and appearance.yaml, never in clawtilla.yaml.
 *
 * The keys are one table (clawt_point_setting_count() / _nth()), which
 * both clients' preferences pages walk; neither lists them itself.
 */

#ifndef CLAWT_POINT_SETTINGS_H
#define CLAWT_POINT_SETTINGS_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include <glib-object.h>

#include "clawt-enums.h"

G_BEGIN_DECLS

/**
 * CLAWT_POINT_CROP_MIN:
 * The smallest crop side, in layout pixels.  A crop smaller than a
 * button shows the model nothing it can read.
 */
#define CLAWT_POINT_CROP_MIN (64)

/**
 * CLAWT_POINT_CROP_MAX:
 * The largest crop side, in layout pixels: a 4K output's width.
 */
#define CLAWT_POINT_CROP_MAX (4096)

/**
 * ClawtPointSettingType:
 * @CLAWT_POINT_SETTING_BOOLEAN: `true` or `false`
 * @CLAWT_POINT_SETTING_STRING: one string; empty means the default
 * @CLAWT_POINT_SETTING_STRINGS: a list of strings
 * @CLAWT_POINT_SETTING_INTEGER: a whole number within the key's range
 * @CLAWT_POINT_SETTING_CHOICE: one of the key's choices
 *
 * The kind of a Point and Chat setting: what its row in a preferences
 * page is, and how its text is read.
 *
 * Since: 0.90.0
 */
typedef enum {
    CLAWT_POINT_SETTING_BOOLEAN = 0,
    CLAWT_POINT_SETTING_STRING,
    CLAWT_POINT_SETTING_STRINGS,
    CLAWT_POINT_SETTING_INTEGER,
    CLAWT_POINT_SETTING_CHOICE
} ClawtPointSettingType;

/**
 * ClawtPointSettingInfo:
 * @key: the key in point.yaml
 * @type: its kind
 * @title: a short label for a preferences row
 * @doc: one paragraph on what it does, for the row's subtitle and the
 *   file's comments
 * @default_text: its default, as text (a list comma-separated)
 * @minimum: the least value of an integer key
 * @maximum: the greatest value of an integer key
 * @choices: (array zero-terminated=1) (nullable): a choice key's values
 *
 * One key of point.yaml, as the table describes it.
 *
 * Since: 0.90.0
 */
typedef struct {
    const gchar            *key;
    ClawtPointSettingType   type;
    const gchar            *title;
    const gchar            *doc;
    const gchar            *default_text;
    gint                    minimum;
    gint                    maximum;
    const gchar * const    *choices;
} ClawtPointSettingInfo;

/**
 * clawt_point_setting_count:
 *
 * Returns: how many keys point.yaml has
 */
guint clawt_point_setting_count(void);

/**
 * clawt_point_setting_nth:
 * @index: from 0 to clawt_point_setting_count() - 1
 *
 * Returns: (transfer none) (nullable): the key's description, or %NULL
 *   past the end
 */
const ClawtPointSettingInfo *clawt_point_setting_nth(guint index);

/**
 * clawt_point_setting_lookup:
 * @key: a key name
 *
 * Returns: (transfer none) (nullable): the key's description, or %NULL
 *   for no such key
 */
const ClawtPointSettingInfo *clawt_point_setting_lookup(const gchar *key);

#define CLAWT_TYPE_POINT_SETTINGS (clawt_point_settings_get_type())

/**
 * ClawtPointSettings:
 *
 * Point and Chat's settings on this machine.  Boxed, copied rather than
 * shared: a capture takes a copy to its worker thread, so a change made
 * in the preferences while one runs reaches the next capture, not half
 * of this one.
 *
 * Since: 0.90.0
 */
typedef struct _ClawtPointSettings ClawtPointSettings;

GType clawt_point_settings_get_type(void) G_GNUC_CONST;

/**
 * clawt_point_settings_new:
 *
 * Returns: (transfer full): every key at its default
 */
ClawtPointSettings *clawt_point_settings_new(void);

/**
 * clawt_point_settings_copy:
 * @self: settings
 *
 * Returns: (transfer full): an independent copy
 */
ClawtPointSettings *clawt_point_settings_copy(ClawtPointSettings *self);

/**
 * clawt_point_settings_free:
 * @self: (transfer full): settings
 */
void clawt_point_settings_free(ClawtPointSettings *self);

/**
 * clawt_point_settings_default_path:
 *
 * Returns: (transfer full): $XDG_CONFIG_HOME/clawtilla/point.yaml
 */
gchar *clawt_point_settings_default_path(void);

/**
 * clawt_point_settings_load:
 * @path: (nullable): the file; %NULL for the default path
 * @error: return location for a #GError
 *
 * Reads point.yaml.  A missing file is every default, not an error.  A
 * file that is not YAML is an error.  A key the table does not know, or
 * a value of the wrong kind, keeps that key's default and is recorded
 * as a problem (clawt_point_settings_get_problems()) for the client to
 * show: one typo must not cost every other setting, and must not pass
 * in silence either.
 *
 * Returns: (transfer full) (nullable): the settings, or %NULL with
 *   @error set
 */
ClawtPointSettings *clawt_point_settings_load(const gchar  *path,
                                              GError      **error);

/**
 * clawt_point_settings_parse:
 * @text: point.yaml's text
 * @error: return location for a #GError
 *
 * clawt_point_settings_load() on text already read.
 *
 * Returns: (transfer full) (nullable): the settings
 */
ClawtPointSettings *clawt_point_settings_parse(const gchar  *text,
                                               GError      **error);

/**
 * clawt_point_settings_to_data:
 * @self: settings
 *
 * point.yaml's text: every key, each with its documentation as a
 * comment.
 *
 * Returns: (transfer full): the text
 */
gchar *clawt_point_settings_to_data(ClawtPointSettings *self);

/**
 * clawt_point_settings_save:
 * @self: settings
 * @path: (nullable): the file; %NULL for the default path
 * @error: return location for a #GError
 *
 * Writes point.yaml atomically, 0600: the deny list says which programs
 * the person keeps secrets in.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_point_settings_save(ClawtPointSettings  *self,
                                   const gchar         *path,
                                   GError             **error);

/**
 * clawt_point_settings_set_key_async:
 * @path: (nullable): the file; %NULL for the default path
 * @key: a key of the settings table
 * @text: its new value, as clawt_point_settings_set_text() takes it
 * @cancellable: (nullable): a #GCancellable
 * @callback: (nullable) (scope async): called when it is written
 * @user_data: for @callback
 *
 * Changes one key of point.yaml and leaves the rest as the file has them
 * now.  Every client on this machine edits the same file, so one that
 * wrote back the whole of what it had read earlier undid whatever another
 * had changed since.
 *
 * On a worker, one at a time and in the order asked for, so two changes
 * to one key end with the later.  A file that cannot be read is an error
 * and is not replaced.
 */
void clawt_point_settings_set_key_async(const gchar         *path,
                                        const gchar         *key,
                                        const gchar         *text,
                                        GCancellable        *cancellable,
                                        GAsyncReadyCallback  callback,
                                        gpointer             user_data);

/**
 * clawt_point_settings_set_key_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the key was written
 */
gboolean clawt_point_settings_set_key_finish(GAsyncResult  *result,
                                             GError       **error);

/**
 * clawt_point_settings_get_problems:
 * @self: settings
 *
 * Returns: (transfer none) (element-type utf8): one sentence per key
 *   that was ignored when the file was read, in order
 */
GPtrArray *clawt_point_settings_get_problems(ClawtPointSettings *self);

/**
 * clawt_point_settings_get_text:
 * @self: settings
 * @key: a key from the table
 *
 * A key's value as text, the way a preferences row shows it and
 * clawt_point_settings_set_text() reads it back: `true`/`false`, the
 * string, a list comma-separated, the number, the choice.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL for no such key
 */
gchar *clawt_point_settings_get_text(ClawtPointSettings *self,
                                     const gchar        *key);

/**
 * clawt_point_settings_set_text:
 * @self: settings
 * @key: a key from the table
 * @text: the new value as text
 * @error: return location for a #GError
 *
 * Sets a key from text, dispatching on its type: a boolean that is not
 * `true` or `false`, an integer out of range or not a number, a choice
 * not in the list or an unknown key is refused and changes nothing.
 *
 * Returns: %TRUE when the value was taken
 */
gboolean clawt_point_settings_set_text(ClawtPointSettings  *self,
                                       const gchar         *key,
                                       const gchar         *text,
                                       GError             **error);

/**
 * clawt_point_settings_get_send_image:
 * @self: settings
 *
 * Returns: whether the cropped picture is sent with a message (default
 *   %TRUE); %FALSE sends the text context only
 */
gboolean clawt_point_settings_get_send_image(ClawtPointSettings *self);

/**
 * clawt_point_settings_get_work_preamble:
 * @self: settings
 *
 * Returns: (transfer none) (nullable): the work-item instruction the
 *   person wrote, or %NULL for clawt_point_work_preamble_default()
 */
const gchar *clawt_point_settings_get_work_preamble(ClawtPointSettings *self);

/**
 * clawt_point_settings_get_deny_apps:
 * @self: settings
 *
 * Returns: (transfer none) (array zero-terminated=1): the deny list's
 *   patterns
 */
const gchar * const *clawt_point_settings_get_deny_apps(
    ClawtPointSettings *self);

/**
 * clawt_point_settings_get_crop:
 * @self: settings
 * @out_width: (out) (optional): the crop's width, layout pixels
 * @out_height: (out) (optional): its height
 */
void clawt_point_settings_get_crop(ClawtPointSettings *self,
                                   gint               *out_width,
                                   gint               *out_height);

/**
 * clawt_point_settings_get_backend:
 * @self: settings
 *
 * Returns: the backend the person chose, or %CLAWT_POINT_BACKEND_NONE
 *   for `auto` (gowl when it answers, else the portals)
 */
ClawtPointBackend clawt_point_settings_get_backend(ClawtPointSettings *self);

/**
 * clawt_point_settings_denies:
 * @self: settings
 * @app_id: (nullable): the application's id
 * @title: (nullable): the window's title
 *
 * The privacy gate: whether a window may be captured at all.  Each
 * pattern of the deny list is a regular expression matched, ignoring
 * case, against @app_id and @title (a pattern that does not compile is
 * matched as a plain substring, so a bad one still denies what it
 * names).  Asked before anything is read from the window -- no frame,
 * no text, no accessibility query.
 *
 * Returns: (transfer full) (nullable): the pattern that matched, or
 *   %NULL when the window may be captured
 */
gchar *clawt_point_settings_denies(ClawtPointSettings *self,
                                   const gchar        *app_id,
                                   const gchar        *title);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtPointSettings, clawt_point_settings_free)


/**
 * clawt_point_settings_get_view_endpoints:
 * @self: the settings
 *
 * Which endpoints turning remote view on offers (`view_endpoints`).
 *
 * Returns: (transfer none) (array zero-terminated=1): endpoint names
 *
 * Since: 0.93.0
 */
const gchar *const *clawt_point_settings_get_view_endpoints(ClawtPointSettings *self);

/**
 * clawt_point_settings_get_view_minutes:
 * @self: the settings
 *
 * Returns: how long remote view stays on by default, in minutes
 *
 * Since: 0.93.0
 */
gint clawt_point_settings_get_view_minutes(ClawtPointSettings *self);

/**
 * clawt_point_settings_get_view_cmacs_socket:
 * @self: the settings
 *
 * Returns: (transfer none) (nullable): the cmacs MCP socket to offer,
 *   or %NULL to find the newest running cmacs's
 *
 * Since: 0.93.0
 */
const gchar *clawt_point_settings_get_view_cmacs_socket(ClawtPointSettings *self);

/**
 * clawt_point_settings_set_scope:
 * @self: the settings
 * @scope: how much of the screen to take
 * @window_id: (nullable): the window, for %CLAWT_POINT_SCOPE_WINDOW
 * @monitor: (nullable): the monitor, for %CLAWT_POINT_SCOPE_SCREEN;
 *   %NULL is the focused one
 *
 * Says what one capture is of.  Never saved: point.yaml holds the
 * person's settings, and this is one request.  Point and Chat's own
 * capture leaves it at %CLAWT_POINT_SCOPE_POINTER.
 *
 * Since: 0.93.0
 */
void clawt_point_settings_set_scope(ClawtPointSettings *self,
                                    ClawtPointScope     scope,
                                    const gchar        *window_id,
                                    const gchar        *monitor);

/**
 * clawt_point_settings_get_scope:
 * @self: the settings
 *
 * Returns: the capture's scope
 *
 * Since: 0.93.0
 */
ClawtPointScope clawt_point_settings_get_scope(ClawtPointSettings *self);

/**
 * clawt_point_settings_get_window_id:
 * @self: the settings
 *
 * Returns: (transfer none) (nullable): the window a
 *   %CLAWT_POINT_SCOPE_WINDOW capture is of
 *
 * Since: 0.93.0
 */
const gchar *clawt_point_settings_get_window_id(ClawtPointSettings *self);

/**
 * clawt_point_settings_get_monitor:
 * @self: the settings
 *
 * Returns: (transfer none) (nullable): the monitor a
 *   %CLAWT_POINT_SCOPE_SCREEN capture is of, or %NULL for the focused one
 *
 * Since: 0.93.0
 */
const gchar *clawt_point_settings_get_monitor(ClawtPointSettings *self);

/**
 * clawt_point_settings_set_identify_only:
 * @self: the settings
 * @identify_only: %TRUE to name the window and read nothing of it
 *
 * A capture that stops after the deny list: the application, title and
 * pointer, no picture and no text.  Cheap enough to go with every
 * message remote view is on for.  Never saved.
 *
 * Since: 0.93.0
 */
void clawt_point_settings_set_identify_only(ClawtPointSettings *self,
                                            gboolean            identify_only);

/**
 * clawt_point_settings_get_identify_only:
 * @self: the settings
 *
 * Returns: whether the capture names the window and reads nothing
 *
 * Since: 0.93.0
 */
gboolean clawt_point_settings_get_identify_only(ClawtPointSettings *self);

G_END_DECLS

#endif /* CLAWT_POINT_SETTINGS_H */
