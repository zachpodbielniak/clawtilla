/*
 * clawt-config.h - clawtilla configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawtilla.yaml is the single source of truth for the fleet.  Each agent's
 * libreclaw config.yaml is rendered from what is here, so editing an agent
 * means editing this file -- from the CLI, from the GTK client, or by hand.
 *
 * Access is by dotted path rather than through a property per option.  With
 * a hundred-odd options that would be a hundred-odd properties to declare,
 * parse, default and keep in step with the schema, and the schema already
 * knows every one of their types and defaults.  Going through the schema
 * means an option added to the table works here immediately, and a value
 * absent from the file falls back to the documented default in one place
 * rather than at each call site.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-types.h"
#include "config/clawt-secret-ref.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_CONFIG (clawt_config_get_type())

G_DECLARE_FINAL_TYPE(ClawtConfig, clawt_config, CLAWT, CONFIG, GObject)

#define CLAWT_TYPE_AGENT_CONFIG (clawt_agent_config_get_type())

GType clawt_agent_config_get_type(void) G_GNUC_CONST;

/* ── Loading and saving ──────────────────────────────────────────── */

/**
 * clawt_config_new:
 *
 * Creates an empty configuration holding schema defaults only.
 *
 * Returns: (transfer full): a new #ClawtConfig
 */
ClawtConfig *clawt_config_new(void);

/**
 * clawt_config_load:
 * @path: (nullable): the file to read, or %NULL for ~/.clawtilla/config.yaml
 * @error: (out) (optional): return location for a #GError
 *
 * Loads a configuration, capturing the author's comments so a later save
 * can put them back.
 *
 * A missing file is not an error: an empty configuration on schema defaults
 * is a valid thing to start a daemon with, and requiring the file to exist
 * first would make the first run a chicken-and-egg problem.
 *
 * Returns: (transfer full) (nullable): the configuration, or %NULL on a
 *   parse error
 */
ClawtConfig *clawt_config_load(const gchar  *path,
                               GError      **error);

/**
 * clawt_config_load_from_string:
 * @yaml: configuration text
 * @error: (out) (optional): return location for a #GError
 *
 * Loads a configuration from memory.  Chiefly for tests.
 *
 * Returns: (transfer full) (nullable): the configuration, or %NULL
 */
ClawtConfig *clawt_config_load_from_string(const gchar  *yaml,
                                           GError      **error);

/**
 * clawt_config_file_unchanged:
 * @self: a #ClawtConfig
 * @error: (out) (optional): return location for a #GError
 *
 * Whether the file still holds what it held when @self last read or
 * wrote it, compared by content (VENTURE #228).  clawt_config_save()
 * and clawt_config_save_text() ask first and refuses with %CLAWT_ERROR_CONFIG_CONFLICT when not; a
 * caller about to change @self in memory may ask too, so a refused save
 * leaves nothing changed.
 *
 * Returns: %TRUE when the file is as it was, or there is none and was none
 */
gboolean clawt_config_file_unchanged(ClawtConfig *self, GError **error);

/**
 * clawt_config_save:
 * @self: a #ClawtConfig
 * @error: (out) (optional): return location for a #GError
 *
 * Writes the configuration back to the file it was loaded from.
 *
 * Written atomically, keeping one ".bak".  Both the schema's documentation
 * and any comments the author added survive: the first because they are
 * re-attached from the schema, the second because they were captured on
 * load.  A save that silently deleted somebody's notes would be worse than
 * refusing to save at all.
 *
 * Once clawt_config_set_save_context() has been called (the daemon does,
 * VENTURE #243) the file is rendered here and written on the config's
 * own thread, in order, with the hand-edit check made there; this then
 * returns %TRUE at once, and what became of the save is learned from a
 * #ClawtConfigSave collected with clawt_config_capture_saves().
 *
 * Returns: %TRUE on success, or when queued
 */
gboolean clawt_config_save(ClawtConfig  *self,
                           GError      **error);

/**
 * ClawtConfigSave: (skip)
 *
 * One queued save (VENTURE #243): reference-counted, answered on the
 * config's save context.
 */
typedef struct _ClawtConfigSave ClawtConfigSave;

/**
 * ClawtConfigSaveFunc: (skip)
 * @save: the save, now written or refused
 * @data: the data given with it
 */
typedef void (*ClawtConfigSaveFunc)(ClawtConfigSave *save, gpointer data);

/**
 * clawt_config_set_save_context: (skip)
 * @self: a #ClawtConfig
 * @context: where a save's result is taken in
 *
 * From now on clawt_config_save() writes on a thread of the config's own
 * rather than on the caller's (VENTURE #243).  Once only.
 */
void clawt_config_set_save_context(ClawtConfig  *self,
                                   GMainContext *context);

/**
 * clawt_config_capture_saves: (skip)
 * @self: a #ClawtConfig
 *
 * Starts collecting the saves queued from here on, so the request that
 * made them can wait for them.  %FALSE when saves are not queued.
 *
 * One opened while another is, which is a request served from inside
 * another's wait, collects until it is taken and the outer one goes on
 * from there: taken innermost first, as nested calls return.
 *
 * Returns: %TRUE when this call opened a collection
 */
gboolean clawt_config_capture_saves(ClawtConfig *self);

/**
 * clawt_config_is_capturing_saves: (skip)
 * @self: a #ClawtConfig
 *
 * Whether a save made now is somebody's already: part of the request
 * being served should join it rather than open one of its own.
 *
 * Returns: %TRUE while a collection is open
 *
 * Since: 0.105.0
 */
gboolean clawt_config_is_capturing_saves(ClawtConfig *self);

/**
 * clawt_config_take_captured_saves: (skip)
 * @self: a #ClawtConfig
 *
 * Ends the collection clawt_config_capture_saves() opened last.
 *
 * Returns: (transfer full) (nullable) (element-type ClawtConfigSave): the
 *   saves, oldest first
 */
GPtrArray *clawt_config_take_captured_saves(ClawtConfig *self);

/**
 * clawt_config_save_ref: (skip)
 * @save: a save
 *
 * Returns: @save
 */
ClawtConfigSave *clawt_config_save_ref(ClawtConfigSave *save);

/**
 * clawt_config_save_unref: (skip)
 * @save: (nullable): a save
 */
void clawt_config_save_unref(ClawtConfigSave *save);

/**
 * clawt_config_save_when_done: (skip)
 * @save: a save
 * @func: called on the save context once it is written or refused
 * @data: data for @func
 *
 * At once when it already is.
 */
void clawt_config_save_when_done(ClawtConfigSave     *save,
                                 ClawtConfigSaveFunc  func,
                                 gpointer             data);

/**
 * clawt_config_save_wait: (skip)
 * @save: a save
 *
 * Waits for the writer and takes the result in: for in-process callers
 * and tests with no loop to come back on.  It blocks the calling thread
 * on the writer's file write, so it must never be called on the daemon's
 * main context; a caller that owns that context waits by iterating it
 * with clawt_config_save_when_done() instead (VENTURE #400).
 */
void clawt_config_save_wait(ClawtConfigSave *save);

/**
 * clawt_config_save_apply: (skip)
 * @save: a save that is written or refused
 *
 * Takes its result in on the main thread, once.  Run for you.
 *
 * Returns: %G_SOURCE_REMOVE
 */
gboolean clawt_config_save_apply(ClawtConfigSave *save);

/**
 * clawt_config_save_get_error: (skip)
 * @save: a save that is done
 *
 * Returns: (transfer none) (nullable): why it was refused, or %NULL
 */
const GError *clawt_config_save_get_error(ClawtConfigSave *save);

/**
 * clawt_config_has_unapplied_saves: (skip)
 * @self: a #ClawtConfig
 *
 * Returns: %TRUE while a save is queued or written but not yet taken in
 *   on the main thread
 */
gboolean clawt_config_has_unapplied_saves(ClawtConfig *self);

/**
 * clawt_config_load_as_saved: (skip)
 * @self: a #ClawtConfig whose saves have all landed
 * @error: (out) (optional): return location for a #GError
 *
 * A fresh config parsed from the text of the last save that landed, with
 * @self's path and the hash of that text -- what clawt_config_load() of
 * the file would give, without reading it (VENTURE #249).  Refused while
 * a save is still queued, or before any has landed.
 *
 * Returns: (transfer full) (nullable): the config, or %NULL with @error
 *   set
 */
ClawtConfig *clawt_config_load_as_saved(ClawtConfig  *self,
                                        GError      **error);

/**
 * clawt_config_wait_for_saves: (skip)
 * @self: a #ClawtConfig
 *
 * Waits until every queued save is written: before the file is read
 * again on a reload, and at shutdown.
 */
void clawt_config_wait_for_saves(ClawtConfig *self);

/**
 * clawt_config_set_save_delay_for_testing: (skip)
 * @self: a #ClawtConfig
 * @delay_ms: how long each queued save waits before it is written
 */
void clawt_config_set_save_delay_for_testing(ClawtConfig *self,
                                             guint        delay_ms);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtConfigSave, clawt_config_save_unref)

/**
 * clawt_config_to_string:
 * @self: a #ClawtConfig
 *
 * Renders the configuration as it would be saved.
 *
 * Returns: (transfer full): the YAML text
 */
gchar *clawt_config_to_string(ClawtConfig *self);

/**
 * ClawtConfigSaveObserver:
 * @config: the config just saved
 * @text: what was written
 * @user_data: what the setter was given
 *
 * Called after every successful clawt_config_save() (since 0.41.0).
 */
typedef void (*ClawtConfigSaveObserver)(ClawtConfig *config,
                                        const gchar *text,
                                        gpointer     user_data);

/**
 * clawt_config_set_save_observer:
 * @func: (nullable) (scope forever): what to call; %NULL for nothing
 * @user_data: passed to @func
 *
 * One observer for the process: the daemon's history of config saves.
 * Every save goes through clawt_config_save(), whichever part of the
 * daemon asked for it, so this is where a version is caught.
 */
void clawt_config_set_save_observer(ClawtConfigSaveObserver func,
                                    gpointer                user_data);

/**
 * clawt_config_save_text:
 * @self: a #ClawtConfig
 * @text: a whole configuration, replacing the file
 * @note: (nullable): kept with the version in the history
 * @error: return location for a #GError
 *
 * Writes @text over the file, as an import or a restore does (since
 * 0.83.9, VENTURE #252): on the writer thread behind every save already
 * queued, captured like clawt_config_save(), and over a hand edit, which
 * a replacement always overwrote.  @self is replaced by @text once it
 * lands -- clawt_config_load_as_saved() then reads @text -- and refuses
 * saves of its own meanwhile, which would otherwise put it back.  With
 * no writer it is written before this returns.
 *
 * Returns: %TRUE when queued or written
 */
gboolean clawt_config_save_text(ClawtConfig  *self,
                                const gchar  *text,
                                const gchar  *note,
                                GError      **error);

/**
 * clawt_config_get_saving_note:
 * @self: a #ClawtConfig
 *
 * While the save observer runs: the note of the save it is told of, or
 * %NULL (since 0.83.9).
 *
 * Returns: (nullable) (transfer none): the note
 */
const gchar *clawt_config_get_saving_note(ClawtConfig *self);

/**
 * clawt_config_get_path:
 * @self: a #ClawtConfig
 *
 * Returns: (transfer none) (nullable): the file this was loaded from
 */
const gchar *clawt_config_get_path(ClawtConfig *self);

/**
 * clawt_config_validate:
 * @self: a #ClawtConfig
 * @error: (out) (optional): return location for the first problem
 *
 * Checks the configuration against the schema.
 *
 * Reports unknown keys, values of the wrong type and missing required
 * fields.  Problems inside an agent block are not errors here -- that agent
 * becomes a shadow instead, so one bad agent cannot stop the daemon
 * starting the others.
 *
 * Returns: %TRUE if the configuration is usable
 */
gboolean clawt_config_validate(ClawtConfig  *self,
                               GError      **error);

/**
 * clawt_config_get_warnings:
 * @self: a #ClawtConfig
 *
 * Problems that did not prevent loading: unknown keys, and agents that
 * became shadows.
 *
 * Returns: (transfer none) (element-type utf8): the warnings
 */
GPtrArray *clawt_config_get_warnings(ClawtConfig *self);

/**
 * clawt_config_validate_file:
 * @path: candidate YAML filename; must exist
 * @strict: fail when loading produces warnings, including shadow agents
 * @warnings: (out) (optional) (transfer full) (element-type utf8): diagnostics
 * @error: (out) (optional): first fatal problem
 *
 * Reads and validates a candidate without creating state, contacting a daemon,
 * or activating agents. Uses the same parser and validation as daemon startup.
 * Unlike clawt_config_load(), a missing file is an error, not an empty fleet.
 * Warnings remain available even when validation fails. Runtime availability
 * of credentials, computers and external services is not checked.
 *
 * Returns: %TRUE when valid under the requested warning policy
 */
gboolean clawt_config_validate_file(const gchar *path,
                                    gboolean strict,
                                    GPtrArray **warnings,
                                    GError **error);

/* ── Reading values ──────────────────────────────────────────────── */

/**
 * clawt_config_get_string:
 * @self: a #ClawtConfig
 * @key: a dotted path such as "daemon.socket"
 *
 * Reads a string, falling back to the schema default.
 *
 * Returns: (transfer none) (nullable): the value
 */
const gchar *clawt_config_get_string(ClawtConfig *self, const gchar *key);

/**
 * clawt_config_get_secret:
 * @self: a #ClawtConfig
 * @key: a dotted path to a %CLAWT_SCHEMA_SECRET key, such as
 *   "mailserver.admin"
 *
 * Reads a fleet-level secret *reference* -- never its value -- in the
 * default backend when it is a bare string.  A reference that does not
 * parse is a warning and no secret, never "none required".
 *
 * Returns: (transfer full) (nullable): the reference, or %NULL if unset
 */
ClawtSecretRef *clawt_config_get_secret(ClawtConfig *self, const gchar *key);

/**
 * clawt_config_get_secret_refs:
 * @self: a #ClawtConfig
 *
 * Everything in the file that a secret could be read by.  Not a list of
 * the keys that hold one, which would be wrong the day one is added: every
 * `{file: ...}`, `{env: ...}` and `{command: ...}`, and every plain string
 * as a reference in the default backend.  So one that is not here is
 * named by nothing.
 *
 * Returns: (transfer container) (element-type ClawtSecretRef): the
 *   references
 *
 * Since: 0.106.0
 */
GPtrArray *clawt_config_get_secret_refs(ClawtConfig *self);

/**
 * clawt_config_get_port:
 * @self: a #ClawtConfig
 * @key: a dotted key whose value is a port
 * @port: (out): the port
 * @error: return location for a #GError
 *
 * Reads a port, refusing a number that is not one.  Anything that is
 * about to listen reads it this way: a cast keeps the low sixteen bits,
 * and a daemon asked for 70001 listened on 4465.
 *
 * Returns: %TRUE with @port set, or %FALSE when the value is not 0 to
 *   65535
 *
 * Since: 0.106.0
 */
gboolean
clawt_config_get_port(ClawtConfig  *self,
                      const gchar  *key,
                      guint16      *port,
                      GError      **error);

/**
 * clawt_config_get_path_value:
 * @self: a #ClawtConfig
 * @key: a dotted path
 *
 * Reads a path, expanding "~" and the XDG variables.
 *
 * Returns: (transfer full) (nullable): the expanded path
 */
gchar *clawt_config_get_path_value(ClawtConfig *self, const gchar *key);

gboolean clawt_config_get_boolean(ClawtConfig *self, const gchar *key);
gint64   clawt_config_get_int(ClawtConfig *self, const gchar *key);
gdouble  clawt_config_get_double(ClawtConfig *self, const gchar *key);

/**
 * clawt_config_call_models_dir:
 * @self: a #ClawtConfig
 *
 * Returns: (transfer full): where a call's local speech models are:
 *   `calls.models_dir`, or `speech-models` in the state directory
 *
 * Since: 0.107.0
 */
gchar *clawt_config_call_models_dir(ClawtConfig *self);

/**
 * clawt_config_get_enum:
 * @self: a #ClawtConfig
 * @key: a dotted path
 *
 * Reads an enum by nickname, falling back to the schema default.
 *
 * Returns: the value, or the enum's first member if the key is unknown
 */
gint clawt_config_get_enum(ClawtConfig *self, const gchar *key);

/**
 * clawt_config_get_string_list:
 * @self: a #ClawtConfig
 * @key: a dotted path
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the strings
 */
GStrv clawt_config_get_string_list(ClawtConfig *self, const gchar *key);

/**
 * clawt_config_has_key:
 * @self: a #ClawtConfig
 * @key: a dotted path
 *
 * Whether the file actually sets @key, as opposed to it having a default.
 *
 * Returns: %TRUE if present in the file
 */
gboolean clawt_config_has_key(ClawtConfig *self, const gchar *key);

/* ── Writing values ──────────────────────────────────────────────── */

gboolean clawt_config_set_string(ClawtConfig *self, const gchar *key,
                                 const gchar *value);
/**
 * clawt_config_set_string_list:
 * @self: a #ClawtConfig
 * @key: a dotted path to a list-valued key
 * @values: (array zero-terminated=1) (nullable): the entries, or %NULL
 *   to clear
 *
 * Writes @key as a YAML sequence.
 *
 * A list written through clawt_config_set_string() is accepted, echoed
 * back and saved, and then read as the schema default -- the reader
 * refuses a scalar where it expects a sequence.  Dispatching on what the
 * schema says a key is, rather than on what the caller happens to have,
 * is what stops that.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_config_set_string_list(ClawtConfig        *self,
                                      const gchar        *key,
                                      const gchar *const *values);

gboolean clawt_config_set_boolean(ClawtConfig *self, const gchar *key,
                                  gboolean value);
gboolean clawt_config_set_int(ClawtConfig *self, const gchar *key,
                              gint64 value);

/**
 * clawt_config_unset:
 * @self: a #ClawtConfig
 * @key: a dotted path
 *
 * Removes @key, so it falls back to its default again.
 *
 * Returns: %TRUE if it was present
 */
gboolean clawt_config_unset(ClawtConfig *self, const gchar *key);

/* ── Agents ──────────────────────────────────────────────────────── */

/**
 * clawt_config_get_agents:
 * @self: a #ClawtConfig
 *
 * Returns: (transfer none) (element-type ClawtAgentConfig): every agent,
 *   in file order
 */
GPtrArray *clawt_config_get_agents(ClawtConfig *self);

/**
 * clawt_config_get_agent:
 * @self: a #ClawtConfig
 * @id: (nullable): an agent id
 *
 * Returns: (transfer none) (nullable): the agent, or %NULL
 */
ClawtAgentConfig *clawt_config_get_agent(ClawtConfig *self, const gchar *id);

/**
 * clawt_config_check_new_agent_id:
 * @self: a #ClawtConfig
 * @id: an id an agent is to be given
 * @error: (out) (optional): return location for a #GError
 *
 * Whether an agent could be given @id: a usable id, not one of the sender
 * names the routing keys on (clawt_agent_id_is_reserved()), and neither
 * an agent's nor a room's already.  One rule for a new agent and a
 * renamed one.
 *
 * Returns: %TRUE if it could
 *
 * Since: 0.104.0
 */
gboolean clawt_config_check_new_agent_id(ClawtConfig  *self,
                                         const gchar  *id,
                                         GError      **error);

/**
 * clawt_config_add_agent:
 * @self: a #ClawtConfig
 * @id: the new agent's id
 * @error: (out) (optional): return location for a #GError
 *
 * Adds an agent with only its id set.
 *
 * Returns: (transfer none) (nullable): the new agent, or %NULL if @id is
 *   invalid or taken
 */
ClawtAgentConfig *clawt_config_add_agent(ClawtConfig  *self,
                                         const gchar  *id,
                                         GError      **error);

/**
 * clawt_config_add_scratch_agent:
 * @self: a #ClawtConfig
 * @id: the scratch agent's id
 * @from_id: the agent whose runtime, model, computer and limits it copies
 * @skill: the one skill it has
 * @workspace: where it works, a directory of its own
 *
 * Adds a temporary agent for a skill test (since 0.50.0): a copy of
 * @from_id with no name, team, roles or other skills of its own, and
 * @skill alone.  It is kept apart from the file's agents, so
 * clawt_config_save(), clawt_config_to_string(), the revision history
 * and a fleet export never contain it; a configuration loaded afresh
 * does not have it.
 *
 * Returns: (transfer none) (nullable): the agent, or %NULL with @error set
 */
ClawtAgentConfig *clawt_config_add_scratch_agent(ClawtConfig  *self,
                                                 const gchar  *id,
                                                 const gchar  *from_id,
                                                 const gchar  *skill,
                                                 const gchar  *workspace,
                                                 GError      **error);

/**
 * clawt_config_remove_scratch_agent:
 * @self: a #ClawtConfig
 * @id: a scratch agent's id
 *
 * Returns: %TRUE if a scratch agent of that id was removed
 */
gboolean clawt_config_remove_scratch_agent(ClawtConfig *self,
                                           const gchar *id);

/**
 * clawt_config_add_rehearsal_agent:
 * @self: a #ClawtConfig
 * @id: the copy's id
 * @from_id: the live agent it stands in for
 * @rehearsal_id: the rehearsal it belongs to
 * @workspace: its cloned workspace, a directory of the rehearsal's own
 * @computer: the computer type nick it runs on: `host` or `container`
 *
 * Adds a rehearsal's copy of @from_id (VENTURE #148), on the scratch
 * agent machinery: never saved, never in a fleet export, gone from a
 * configuration loaded afresh.  Unlike a skill test's scratch agent it
 * keeps the agent's roles, team and skills -- it is the agent as it
 * is -- and drops everything that could reach somebody: integrations,
 * the broker's server, the libreclaw escape hatch, the browser, its
 * federation reach and its reviewer.  It is confined (`runtime.confine:
 * bwrap`, `runtime.network: gated`), sees no exchange directory and no
 * fleet default mounts, and every mount of the live agent is rebound
 * read-only onto the same source.
 *
 * Returns: (transfer none) (nullable): the copy, or %NULL with @error set
 *
 * Since: 0.82.0
 */
ClawtAgentConfig *clawt_config_add_rehearsal_agent(ClawtConfig  *self,
                                                   const gchar  *id,
                                                   const gchar  *from_id,
                                                   const gchar  *rehearsal_id,
                                                   const gchar  *workspace,
                                                   const gchar  *computer,
                                                   GError      **error);

/**
 * clawt_config_adopt_scratch_agent:
 * @self: a #ClawtConfig
 * @agent: a scratch agent of another configuration
 *
 * Copies @agent's entry, as it stands, into @self's scratch agents: how
 * a reload carries a running rehearsal's copies across.
 *
 * Returns: %TRUE when it was added
 *
 * Since: 0.82.0
 */
gboolean clawt_config_adopt_scratch_agent(ClawtConfig      *self,
                                          ClawtAgentConfig *agent);

/**
 * clawt_agent_config_get_rehearsal_id:
 * @agent: an agent's configuration
 *
 * Returns: (transfer none) (nullable): the rehearsal @agent is a copy
 *   for, or %NULL for any other agent -- a file agent cannot be one
 *
 * Since: 0.82.0
 */
const gchar *clawt_agent_config_get_rehearsal_id(ClawtAgentConfig *agent);

/**
 * clawt_agent_config_is_scratch:
 * @agent: an agent's configuration
 *
 * Returns: %TRUE for an agent added with clawt_config_add_scratch_agent()
 */
gboolean clawt_agent_config_is_scratch(ClawtAgentConfig *agent);

/**
 * clawt_config_add_ephemeral_agent:
 * @self: a #ClawtConfig
 * @id: the new agent's id
 * @from_id: the agent whose runtime, confinement, model, computer, tools
 *   and skills it copies -- the agent spawning it
 * @error: return location for why not
 *
 * Adds an ephemeral agent (since 0.55.0): a copy of how @from_id runs,
 * without its identity, team, roles, integrations or routines, and with
 * `tools.ephemeral` and `tools.manage_fleet` off, so one cannot spawn
 * another or grow the fleet.  Like a scratch agent it is kept apart from
 * the file's agents, so no save, revision or export of clawtilla.yaml
 * ever contains it; unlike one, the daemon writes it to its own store
 * (`<state_dir>/ephemeral.yaml`) and adds it back after every load,
 * until the agent that spawned it reaps it.  The caller sets the rest
 * with clawt_agent_config_set_from_string() and
 * clawt_agent_config_set_ephemeral_string().
 *
 * Returns: (transfer none) (nullable): the agent, or %NULL with @error set
 */
ClawtAgentConfig *clawt_config_add_ephemeral_agent(ClawtConfig  *self,
                                                   const gchar  *id,
                                                   const gchar  *from_id,
                                                   GError      **error);

/**
 * clawt_config_remove_ephemeral_agent:
 * @self: a #ClawtConfig
 * @id: an ephemeral agent's id
 *
 * Returns: %TRUE if an ephemeral agent of that id was removed
 */
gboolean clawt_config_remove_ephemeral_agent(ClawtConfig *self, const gchar *id);

/**
 * clawt_agent_config_is_ephemeral:
 * @agent: an agent's configuration
 *
 * Returns: %TRUE for an agent added with clawt_config_add_ephemeral_agent()
 */
gboolean clawt_agent_config_is_ephemeral(ClawtAgentConfig *agent);

/**
 * clawt_agent_config_get_ephemeral_string:
 * @agent: an agent's configuration
 * @field: `parent`, `created_at`, `brief`, `done_at` or `reminded_at`
 *
 * One of the fields the daemon keeps on an ephemeral agent, stored as
 * `ephemeral_<field>` in its entry.  %NULL on any other agent, whatever
 * its entry says: a file agent cannot make itself somebody's ephemeral.
 *
 * Returns: (transfer none) (nullable): the value
 */
const gchar *clawt_agent_config_get_ephemeral_string(ClawtAgentConfig *agent,
                                                     const gchar      *field);

/**
 * clawt_agent_config_set_ephemeral_string:
 * @agent: an ephemeral agent's configuration
 * @field: the field, as for clawt_agent_config_get_ephemeral_string()
 * @value: (nullable): the value, or %NULL to clear it
 *
 * Returns: %FALSE when @agent is not ephemeral
 */
gboolean clawt_agent_config_set_ephemeral_string(ClawtAgentConfig *agent,
                                                 const gchar      *field,
                                                 const gchar      *value);

/**
 * clawt_config_ephemeral_to_string:
 * @self: a #ClawtConfig
 *
 * The ephemeral agents as the store's YAML document.
 *
 * Returns: (transfer full): the document
 */
gchar *clawt_config_ephemeral_to_string(ClawtConfig *self);

/**
 * clawt_config_dup_relay_yaml:
 * @self: a #ClawtConfig
 * @agent: one of its agents
 *
 * What the relays of @agent's connectors read, as a configuration of its
 * own: that agent's id, its provider and the connectors it is granted,
 * with the few fleet settings a relay asks for.  A relay runs where the
 * agent does, in its box when it has one, so nothing about another agent
 * is in it, and no secret or reference to one.
 *
 * Returns: (transfer full): the document
 *
 * Since: 0.106.0
 */
gchar *clawt_config_dup_relay_yaml(ClawtConfig      *self,
                                   ClawtAgentConfig *agent);

/**
 * clawt_config_ephemeral_load:
 * @self: a #ClawtConfig
 * @yaml: (nullable): the store's document
 * @skipped: (nullable) (element-type utf8): where to add why an entry
 *   was not added
 *
 * Adds every ephemeral agent in @yaml.
 *
 * Returns: how many were added
 */
guint clawt_config_ephemeral_load(ClawtConfig *self,
                                  const gchar *yaml,
                                  GPtrArray   *skipped);

/**
 * clawt_config_remove_agent:
 * @self: a #ClawtConfig
 * @id: an agent id
 *
 * Returns: %TRUE if the agent existed
 */
gboolean clawt_config_remove_agent(ClawtConfig *self, const gchar *id);

/**
 * clawt_config_rename_agent:
 * @self: a #ClawtConfig
 * @from: the agent's id now
 * @to: the id it is to have
 * @out_references: (out) (optional): how many other values named @from
 *   and now name @to
 * @error: (out) (optional): return location for a #GError
 *
 * Renames an agent in the configuration: its entry's `id`, and every
 * value of every key the schema marks %CLAWT_SCHEMA_FLAG_AGENT_REF that
 * is @from -- a room's members, a routine's agent, the chief of staff,
 * another agent's review_by -- wherever it sits, at the top, in a list
 * of entries or inside any agent's block.  The schema is walked, never a
 * list of keys kept here; the `agent` a routine's condition is about and
 * the agent selectors in `federation.rules` follow too, by their own
 * grammars.  Nothing is saved: the caller saves.
 *
 * Refused when @from is no agent in the file (a scratch, ephemeral or
 * rehearsal agent is not), and when a new agent could not be given @to
 * (clawt_config_check_new_agent_id()).
 *
 * Returns: %TRUE if it was renamed
 *
 * Since: 0.92.0
 */
gboolean clawt_config_rename_agent(ClawtConfig  *self,
                                   const gchar  *from,
                                   const gchar  *to,
                                   guint        *out_references,
                                   GError      **error);

/**
 * clawt_config_add_room:
 * @self: a #ClawtConfig
 * @id: the room's id
 * @name: (nullable): display name
 * @members: (nullable): comma-separated agent ids
 * @error: (out) (optional): return location for a #GError
 *
 * Adds a `rooms:` entry, so a room made from a client survives a
 * restart.
 *
 * Writing the config is not creating the room, exactly as it is not for
 * an agent: clawt_config_save() and a manager reload are both still
 * required.
 *
 * Returns: %TRUE if it was added
 */
gboolean clawt_config_add_room(ClawtConfig  *self,
                               const gchar  *id,
                               const gchar  *name,
                               const gchar  *members,
                               GError      **error);

/**
 * clawt_config_remove_room:
 * @self: a #ClawtConfig
 * @id: the room
 *
 * Removes its `rooms:` entry.  The transcript on disk is left alone --
 * removing a room is a configuration change, and destroying the record
 * of what was said in it is not.
 *
 * Returns: %TRUE if there was one
 */
gboolean clawt_config_remove_room(ClawtConfig *self, const gchar *id);

/**
 * clawt_config_set_room_string:
 * @self: a #ClawtConfig
 * @id: the room
 * @key: which key
 * @value: (nullable): the value, or %NULL to remove the key
 *
 * Returns: %TRUE if the room exists
 */
gboolean clawt_config_set_room_string(ClawtConfig *self,
                                      const gchar *id,
                                      const gchar *key,
                                      const gchar *value);

/**
 * clawt_config_set_room_members:
 * @self: a #ClawtConfig
 * @id: the room
 * @members: (nullable): comma-separated agent ids
 *
 * Written as a YAML sequence, because a list written as a scalar is
 * accepted, echoed back and read as the default -- which for members is
 * a room with nobody in it, reported as saved.
 *
 * Returns: %TRUE if the room exists
 */
gboolean clawt_config_set_room_members(ClawtConfig *self,
                                       const gchar *id,
                                       const gchar *members);

/**
 * clawt_config_set_room_boolean:
 * @self: a #ClawtConfig
 * @id: the room
 * @key: which key
 * @value: the value
 *
 * Returns: %TRUE if the room exists
 */
gboolean clawt_config_set_room_boolean(ClawtConfig *self,
                                       const gchar *id,
                                       const gchar *key,
                                       gboolean     value);

/**
 * clawt_config_set_room_int:
 * @self: a #ClawtConfig
 * @id: the room
 * @key: which key
 * @value: the value
 *
 * Returns: %TRUE if the room exists
 */
gboolean clawt_config_set_room_int(ClawtConfig *self,
                                   const gchar *id,
                                   const gchar *key,
                                   gint64       value);

/**
 * clawt_config_adopt_libreclaw:
 * @agent: the agent being imported
 * @config_path: a standalone libreclaw config.yaml, which may not exist
 *
 * Takes what a standalone libreclaw instance said about itself.
 *
 * A libreclaw instance run by hand keeps its provider, model and
 * identity files in its own config.yaml. An import that ignored them
 * would quietly move the agent onto the fleet defaults -- the persona
 * would arrive and the way it thinks would not.
 *
 * Only keys the agent has not already been given are taken, and only
 * ones clawtilla owns: the rest of that file is regenerated on every
 * start and anything else in it would be overwritten anyway.
 *
 * Returns: how many settings were adopted
 */
guint clawt_config_adopt_libreclaw(ClawtAgentConfig *agent,
                                   const gchar      *config_path);

/* ── One agent's configuration ───────────────────────────────────── */

/**
 * ClawtRoomSpec:
 * @id: the room id
 * @name: (nullable): display name
 * @members: (array zero-terminated=1) (nullable): agent ids
 * @require_mention: whether members only respond when named
 * @require_mention_set: whether the config said so, as against the value
 *   being the resolved default -- a room that declares nothing takes the
 *   member count into account, and only #ClawtRoom can see that
 * @max_hops: this room's hop limit, or 0 to use the global one
 * @turn_timeout_seconds: how long a member may hold this room's turn,
 *   or 0 for no bound
 * @order: where it sits in the sidebar, among the agents
 * @team: (nullable): which team's group it appears under
 * @catchup_messages: how much of the room a member is caught up on when
 *   it is named
 * @max_chain: how many replies one thread of a round may run to, or 0
 *   for no cap (`rooms.max_chain`)
 *
 * One entry from the config's `rooms:` list.
 */
typedef struct {
    gchar    *id;
    gchar    *name;
    GStrv     members;
    gboolean  require_mention;
    gboolean  require_mention_set;
    guint     max_hops;
    guint     turn_timeout_seconds;
    gint      order;
    gchar    *team;
    guint     catchup_messages;
    guint     max_chain;
} ClawtRoomSpec;

void clawt_room_spec_free(ClawtRoomSpec *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtRoomSpec, clawt_room_spec_free)

/**
 * ClawtTeamSpec:
 * @id: the team id, and what `agents.team` names
 * @name: (nullable): display name; the id when unset
 * @description: (nullable): what the team is for, written for whoever
 *   is deciding where a piece of work goes
 * @color: (nullable): accent colour, as a hex string
 * @order: where it sits in a list, lowest first
 * @broker_server: (nullable): the team's gateway server on the
 *   integration broker (`teams.broker_server`)
 * @tags: (array zero-terminated=1) (nullable): `teams.tags`, as written
 *   (since 0.55.0)
 *
 * One entry from the config's `teams:` list.
 */
typedef struct {
    gchar *id;
    gchar *name;
    gchar *description;
    gchar *color;
    gint   order;
    gchar *broker_server;
    GStrv  tags;
} ClawtTeamSpec;

void clawt_team_spec_free(ClawtTeamSpec *self);

/**
 * ClawtProjectSpec:
 * @id: the project id (`projects.id`)
 * @name: (nullable): display name; the id when unset
 * @directory: (nullable): its repository or directory, expanded
 * @goal: (nullable): what it is for
 * @review_by: (nullable): who reviews its work, as `agents.review_by`
 * @agents: (array zero-terminated=1) (nullable): who works in it
 * @monthly_budget_usd: its budget per calendar month; 0 for none
 * @budget_warn_percent: where the operator is warned
 * @budget_hard_stop: whether new work is refused past the budget
 * @venture_repo_id: the VENTURE `forge_repo` its tasks are mirrored
 *   against, over matching their remotes; 0 for none (since 0.44.0)
 * @venture_milestone_id: the VENTURE milestone its tickets are filed
 *   under, and its agents told about; 0 for none (since 0.46.0)
 * @venture_goal_id: likewise, a VENTURE goal (since 0.46.0)
 *
 * One entry from the config's `projects:` list (since 0.40.0).
 */
typedef struct {
    gchar    *id;
    gchar    *name;
    gchar    *directory;
    gchar    *goal;
    gchar    *review_by;
    gchar   **agents;
    gdouble   monthly_budget_usd;
    gint      budget_warn_percent;
    gboolean  budget_hard_stop;
    gint64    venture_repo_id;
    gint64    venture_milestone_id;
    gint64    venture_goal_id;
} ClawtProjectSpec;

void clawt_project_spec_free(ClawtProjectSpec *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtProjectSpec, clawt_project_spec_free)

/**
 * clawt_project_spec_brief:
 * @self: a #ClawtProjectSpec
 *
 * The sentence an assignee in the project is told: its name and goal.
 *
 * Returns: (transfer full): the sentence
 */
gchar *clawt_project_spec_brief(ClawtProjectSpec *self);

/**
 * clawt_project_spec_has_agent:
 * @self: a #ClawtProjectSpec
 * @agent_id: an agent id
 *
 * Returns: whether @agent_id works in it -- every agent does when its
 *   `agents` list is empty
 */
gboolean clawt_project_spec_has_agent(ClawtProjectSpec *self,
                                      const gchar      *agent_id);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtTeamSpec, clawt_team_spec_free)

/**
 * ClawtAccountSpec:
 * @id: the account id, and what `agents.model.account` names
 * @provider: the agent CLI the login is for
 * @config_dir: the directory the CLI keeps the login in, ~ expanded
 * @description: (nullable): whose login this is
 * @pay_per_use: the login bills each use (an API key) rather than drawing
 *   on a subscription's limit (`accounts.pay_per_use`)
 *
 * One entry from the config's `accounts:` list.
 */
typedef struct {
    gchar   *id;
    gchar   *provider;
    gchar   *config_dir;
    gchar   *description;
    gboolean pay_per_use;
} ClawtAccountSpec;

void clawt_account_spec_free(ClawtAccountSpec *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtAccountSpec, clawt_account_spec_free)

/**
 * clawt_config_get_browser_ids:
 * @self: a #ClawtConfig
 *
 * The ids of the shared browser sessions under `browsers:`, in file order.
 *
 * Returns: (transfer full) (element-type utf8): the ids
 */
GPtrArray *clawt_config_get_browser_ids(ClawtConfig *self);

/**
 * clawt_config_get_computer_ids:
 * @self: a #ClawtConfig
 *
 * The ids of the machines declared under `computers:`, in file order --
 * the machines agents can share with `computer.use`.
 *
 * Returns: (transfer full) (element-type utf8): the ids
 */
GPtrArray *clawt_config_get_computer_ids(ClawtConfig *self);

/**
 * clawt_config_has_computer:
 * @self: a #ClawtConfig
 * @computer_id: (nullable): an id
 *
 * Returns: %TRUE when `computers:` declares @computer_id
 */
gboolean clawt_config_has_computer(ClawtConfig *self, const gchar *computer_id);

/**
 * clawt_config_get_computer_string:
 * @self: a #ClawtConfig
 * @computer_id: (nullable): a shared computer's id
 * @key: the key inside the entry, spelled as an agent's `computer.*` key
 *   without its `computer.` prefix (`type`, `description`, `container.image`)
 *
 * The value as written in the entry, with no fallback: an agent on the
 * machine reads its effective values through its own getters.
 *
 * Returns: (transfer none) (nullable): the value
 */
const gchar *clawt_config_get_computer_string(ClawtConfig *self,
                                              const gchar *computer_id,
                                              const gchar *key);

/**
 * clawt_config_get_accounts:
 * @self: a #ClawtConfig
 *
 * The accounts declared in the config, in file order.  An entry missing
 * its id, provider or directory is skipped with a warning.
 *
 * Returns: (transfer full) (element-type ClawtAccountSpec): the accounts
 */
GPtrArray *clawt_config_get_accounts(ClawtConfig *self);

/**
 * ClawtVaultEntry:
 * @name: what an agent asks for (`vault.name`)
 * @description: (nullable): whose login it is
 * @kind: a password, or a TOTP seed the daemon turns into a code
 * @secret: the reference the value is resolved through, never the value
 * @sites: (array zero-terminated=1): the hosts it may be typed into
 *
 * One entry from the config's `vault:` list (since 0.25.0).  Holds no
 * secret: the value is resolved through @secret at the moment of a fill.
 */
typedef struct {
    gchar          *name;
    gchar          *description;
    ClawtVaultKind  kind;
    ClawtSecretRef *secret;
    GStrv           sites;
} ClawtVaultEntry;

/**
 * clawt_vault_entry_free:
 * @self: (nullable): a #ClawtVaultEntry
 *
 * Frees @self.
 */
void clawt_vault_entry_free(ClawtVaultEntry *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtVaultEntry, clawt_vault_entry_free)

/**
 * clawt_config_get_vault:
 * @self: a #ClawtConfig
 *
 * The `vault:` entries, in file order.  One missing its name, its secret
 * or its sites, or with a kind or reference that does not parse, is
 * skipped with a warning: an entry that cannot be filled safely is not
 * offered at all.
 *
 * Returns: (transfer full) (element-type ClawtVaultEntry): the entries
 */
GPtrArray *clawt_config_get_vault(ClawtConfig *self);

/**
 * clawt_config_get_vault_entry: (skip)
 * @self: a #ClawtConfig
 * @name: the entry's name
 *
 * Returns: (transfer full) (nullable): the entry, or %NULL
 */
ClawtVaultEntry *clawt_config_get_vault_entry(ClawtConfig *self, const gchar *name);

/**
 * clawt_vault_entry_allows_host:
 * @self: a #ClawtVaultEntry
 * @host: (nullable): the host of the page a fill would type into
 *
 * Whether @host is one of the entry's sites or a subdomain of one,
 * compared without case.  %NULL or empty fails: a page whose address
 * cannot be read is never filled.
 *
 * Returns: %TRUE when the secret may be typed on @host
 */
gboolean clawt_vault_entry_allows_host(ClawtVaultEntry *self, const gchar *host);

/**
 * clawt_config_get_account: (skip)
 * @self: a #ClawtConfig
 * @account_id: which account
 *
 * Returns: (transfer full) (nullable): the account, or %NULL
 */
ClawtAccountSpec *clawt_config_get_account(ClawtConfig *self,
                                           const gchar *account_id);

/**
 * clawt_config_add_account:
 * @self: a #ClawtConfig
 * @account_id: the new account's id
 * @provider: the agent CLI the login is for
 * @config_dir: the directory the CLI keeps the login in
 * @description: (nullable): whose login this is
 * @error: return location for a #GError
 *
 * Adds an entry to `accounts:`.  Saving is the caller's.
 *
 * Returns: %TRUE when added; %FALSE for a bad or taken id, or a CLI that
 *   cannot take an account
 */
gboolean clawt_config_add_account(ClawtConfig  *self,
                                  const gchar  *account_id,
                                  const gchar  *provider,
                                  const gchar  *config_dir,
                                  const gchar  *description,
                                  GError      **error);

/**
 * clawt_config_remove_account:
 * @self: a #ClawtConfig
 * @account_id: which account
 *
 * Removes an entry from `accounts:`.  Agents naming it become shadows at
 * the next revalidation, which is the honest answer: they can no longer
 * log in as it.
 *
 * Returns: %TRUE when an entry was removed
 */
gboolean clawt_config_remove_account(ClawtConfig *self,
                                     const gchar *account_id);

/**
 * clawt_account_check:
 * @account: the account
 * @agent_provider: the provider the agent runs on
 * @error: return location for why it cannot be used
 *
 * Whether an agent on @agent_provider can log in as @account: the two must
 * be the same CLI, and the CLI must be one that can be pointed at another
 * login at all.  The second is asked of the CLI client itself, not of a
 * list kept here.
 *
 * Returns: %TRUE when the agent can use the account
 */
gboolean clawt_account_check(const ClawtAccountSpec *account,
                             const gchar            *agent_provider,
                             GError                **error);

/**
 * clawt_config_check_fallbacks:
 * @self: a #ClawtConfig
 * @provider: (nullable): the agent's own provider
 * @account_id: (nullable): the agent's own account, or %NULL for the
 *   CLI's default login
 * @fallbacks: (element-type ClawtModelFallback): the list to check
 * @error: return location for what is wrong with it
 *
 * Whether an agent on @provider (logged in as @account_id) can have
 * @fallbacks.  Each entry's provider must be one an agent can run, its
 * account must exist and be a login for that provider
 * (clawt_account_check()), and no entry may be another sign-in to a
 * subscription an earlier entry -- or the agent itself -- already uses.
 *
 * The last is libreclaw's rule, asked of lc_failover_add_fallback()
 * rather than restated: the two halves of one refusal kept apart are how
 * a list clawtilla accepts comes to be one libreclaw silently shortens.
 *
 * Called at load, where a failure makes the agent a shadow with the
 * reason, and by `agent.set`, which refuses the list where it arrives.
 *
 * Returns: %TRUE when the list can be used
 */
gboolean clawt_config_check_fallbacks(ClawtConfig  *self,
                                      const gchar  *provider,
                                      const gchar  *account_id,
                                      GPtrArray    *fallbacks,
                                      GError      **error);

/**
 * clawt_config_get_teams:
 * @self: a #ClawtConfig
 *
 * The teams declared in the config, in the order they should be shown.
 *
 * Returns: (transfer full) (element-type ClawtTeamSpec): the teams
 */
GPtrArray *clawt_config_get_teams(ClawtConfig *self);

/**
 * clawt_config_get_team: (skip)
 * @self: a #ClawtConfig
 * @team_id: which team
 *
 * Returns: (transfer full) (nullable): the team, or %NULL
 */
ClawtTeamSpec *clawt_config_get_team(ClawtConfig *self,
                                     const gchar *team_id);

/**
 * clawt_config_get_projects:
 * @self: a #ClawtConfig
 *
 * Returns: (transfer full) (element-type ClawtProjectSpec): the projects,
 *   in the order they are written
 */
GPtrArray *clawt_config_get_projects(ClawtConfig *self);

/**
 * clawt_config_get_project: (skip)
 * @self: a #ClawtConfig
 * @project_id: (nullable): which project
 *
 * Returns: (transfer full) (nullable): the project, or %NULL
 */
ClawtProjectSpec *clawt_config_get_project(ClawtConfig *self,
                                           const gchar *project_id);

/**
 * clawt_config_add_project:
 * @self: a #ClawtConfig
 * @project_id: the id for the new project
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE on success; a taken or unusable id is refused
 */
gboolean clawt_config_add_project(ClawtConfig  *self,
                                  const gchar  *project_id,
                                  GError      **error);

/**
 * clawt_config_set_project_value:
 * @self: a #ClawtConfig
 * @project_id: which project
 * @key: the field, as it appears in the schema under `projects.`
 * @value: (nullable): the new value, as text; %NULL or empty removes it
 * @error: (out) (optional): return location for a #GError
 *
 * Writes one project field, typed as the schema says: a number for the
 * budget, a boolean for the hard stop, a list (comma-separated) for
 * `agents`.  The id cannot be changed here.
 *
 * Returns: %TRUE when written
 */
gboolean clawt_config_set_project_value(ClawtConfig  *self,
                                        const gchar  *project_id,
                                        const gchar  *key,
                                        const gchar  *value,
                                        GError      **error);

/**
 * clawt_config_remove_project:
 * @self: a #ClawtConfig
 * @project_id: which project
 *
 * Tasks naming it keep the name, for their history; new work cannot.
 *
 * Returns: %TRUE when a project was removed
 */
gboolean clawt_config_remove_project(ClawtConfig *self,
                                     const gchar *project_id);

/**
 * clawt_config_add_team:
 * @self: a #ClawtConfig
 * @team_id: the id for the new team
 * @error: (out) (optional): return location for a #GError
 *
 * Adds a team. Refuses an id that is already taken, and one that is not
 * a usable identifier -- a team is addressed by this from agents, tools
 * and the command line.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_config_add_team(ClawtConfig  *self,
                               const gchar  *team_id,
                               GError      **error);

/**
 * clawt_config_set_team_string:
 * @self: a #ClawtConfig
 * @team_id: which team
 * @key: the field, as it appears in the schema under `teams.`; a dotted
 *   one, such as `computer.container.cpus`, is written nested
 * @value: (nullable): the new value, or %NULL or "" to remove the key
 *
 * Returns: %TRUE when the team exists
 */
gboolean clawt_config_set_team_string(ClawtConfig *self,
                                      const gchar *team_id,
                                      const gchar *key,
                                      const gchar *value);

/**
 * clawt_config_set_team_string_list:
 * @self: a #ClawtConfig
 * @team_id: which team
 * @key: the field, as it appears in the schema under `teams.`
 * @values: (array zero-terminated=1) (nullable): the entries, or %NULL
 *   to remove the key
 *
 * Writes a list-valued team field, such as `teams.skills`.
 *
 * Returns: %TRUE when the team exists
 */
gboolean clawt_config_set_team_string_list(ClawtConfig        *self,
                                           const gchar        *team_id,
                                           const gchar        *key,
                                           const gchar *const *values);

/**
 * clawt_config_get_team_string_list:
 * @self: a #ClawtConfig
 * @team_id: which team
 * @key: the field, as it appears in the schema under `teams.`
 *
 * A list-valued team field, such as `teams.skills`.
 *
 * #ClawtTeamSpec deliberately carries only the fields that decide how a
 * team is *drawn* -- name, description, colour, order.  A list a team
 * hands to its members is not one of those, and adding it to the struct
 * would mean every caller that builds a spec had to know about it.
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the
 *   values, or %NULL when the team or the key is absent
 */
GStrv clawt_config_get_team_string_list(ClawtConfig *self,
                                        const gchar *team_id,
                                        const gchar *key);

/**
 * clawt_config_remove_team:
 * @self: a #ClawtConfig
 * @team_id: which team
 *
 * Removes the team. Agents naming it are left alone and become
 * teamless, which is a state they are allowed to be in -- rewriting
 * every one of them from here would be a second thing to get wrong.
 *
 * Returns: %TRUE when a team was removed
 */
gboolean clawt_config_remove_team(ClawtConfig *self, const gchar *team_id);

/**
 * clawt_config_get_rooms:
 * @self: a #ClawtConfig
 *
 * The standing rooms declared in the config.
 *
 * Returns: (transfer full) (element-type ClawtRoomSpec): the rooms
 */
GPtrArray *clawt_config_get_rooms(ClawtConfig *self);

/**
 * ClawtCostTagRule:
 * @origin: a glob on a turn's origin label, as "routine:*"
 * @tags: (array zero-terminated=1) (nullable): the tags a matching turn
 *   gets
 *
 * One entry from the config's `cost.tag_rules:` list.
 *
 * Since: 0.84.0
 */
typedef struct {
    gchar *origin;
    GStrv  tags;
} ClawtCostTagRule;

void clawt_cost_tag_rule_free(ClawtCostTagRule *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtCostTagRule, clawt_cost_tag_rule_free)

/**
 * clawt_config_get_cost_tag_rules:
 * @self: a #ClawtConfig
 *
 * The `cost.tag_rules`, in the order written: the first a turn's origin
 * matches is the one that tags it.
 *
 * Returns: (transfer full) (element-type ClawtCostTagRule): the rules
 * Since: 0.84.0
 */
GPtrArray *clawt_config_get_cost_tag_rules(ClawtConfig *self);

/**
 * clawt_config_check_cost_tags:
 * @self: a #ClawtConfig
 * @tags: (nullable) (array zero-terminated=1): tag names
 * @error: (out) (optional): names the first unknown tag and lists the
 *   known ones
 *
 * Whether every name in @tags is in `cost.tags`.  A tag outside the
 * vocabulary would be a region nobody asked for, splitting one kind of
 * work over two spellings.
 *
 * Returns: %TRUE when all are known, or @tags is empty
 * Since: 0.84.0
 */
gboolean clawt_config_check_cost_tags(ClawtConfig        *self,
                                      const gchar *const *tags,
                                      GError            **error);

/**
 * clawt_agent_config_get_id:
 * @self: a #ClawtAgentConfig
 *
 * Returns: (transfer none): the agent's id
 */
const gchar *clawt_agent_config_get_id(ClawtAgentConfig *self);

/**
 * clawt_agent_config_get_config:
 * @self: a #ClawtAgentConfig
 *
 * The fleet configuration this agent was read out of.
 *
 * For the few decisions that are the fleet's rather than the agent's.
 * clawt_agent_config_get_string() and its kin resolve an agent-relative
 * key to a fleet one through the schema, which is the right route for
 * anything an agent may override -- but a `daemon.*` key is deliberately
 * not overridable, so there is no agent-relative spelling of it to
 * resolve, and asking for one returns the schema default rather than
 * what the file says.  A caller that needs the fleet's own answer has to
 * ask the fleet.
 *
 * Unowned: a #ClawtConfig outlives the agents it holds.
 *
 * Returns: (transfer none) (nullable): the fleet configuration
 */
ClawtConfig *clawt_agent_config_get_config(ClawtAgentConfig *self);

/**
 * clawt_agent_config_get_string:
 * @self: a #ClawtAgentConfig
 * @key: a path relative to the agent, such as "model.model"
 *
 * Reads a value, falling back first to the matching `defaults.*` key and
 * then to the schema default.
 *
 * The two-step fallback is what makes `defaults:` meaningful: an agent that
 * says nothing about its model should follow the fleet's default, not the
 * schema's.
 *
 * Returns: (transfer none) (nullable): the value
 */
const gchar *clawt_agent_config_get_string(ClawtAgentConfig *self,
                                           const gchar      *key);

gchar   *clawt_agent_config_get_path_value(ClawtAgentConfig *self,
                                           const gchar      *key);
gboolean clawt_agent_config_get_boolean(ClawtAgentConfig *self,
                                        const gchar      *key);
gint64   clawt_agent_config_get_int(ClawtAgentConfig *self,
                                    const gchar      *key);
gint     clawt_agent_config_get_enum(ClawtAgentConfig *self,
                                     const gchar      *key);

/**
 * clawt_agent_config_get_string_list:
 * @self: a #ClawtAgentConfig
 * @key: a path relative to the agent
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the strings
 */
GStrv    clawt_agent_config_get_string_list(ClawtAgentConfig *self,
                                            const gchar      *key);
/**
 * ClawtSettingSource:
 * @CLAWT_SETTING_FROM_NONE: set nowhere; podman's own default applies
 * @CLAWT_SETTING_FROM_AGENT: the agent's own block (or, for an agent on a
 *   shared machine, that machine's entry under `computers:`)
 * @CLAWT_SETTING_FROM_TEAM: the agent's team, `teams[].computer.container`
 * @CLAWT_SETTING_FROM_DEFAULTS: the fleet, `defaults.container`
 *
 * Where a container limit an agent has came from.
 */
typedef enum {
    CLAWT_SETTING_FROM_NONE = 0,
    CLAWT_SETTING_FROM_AGENT,
    CLAWT_SETTING_FROM_TEAM,
    CLAWT_SETTING_FROM_DEFAULTS
} ClawtSettingSource;

/**
 * clawt_setting_source_nick:
 * @source: a #ClawtSettingSource
 *
 * Returns: (transfer none): "", "agent", "team" or "defaults"
 */
const gchar *clawt_setting_source_nick(ClawtSettingSource source);

/**
 * clawt_container_limit_fleet_key:
 * @key: an agent-relative limit key, "computer.container.cpus"
 *
 * Where the fleet-wide default for @key is written: "defaults.container.cpus".
 * Not `defaults.computer.container.*`, because `defaults.computer` is
 * already the computer type, a scalar, and cannot also hold a section.
 *
 * Returns: (transfer full): the fleet key
 */
gchar *clawt_container_limit_fleet_key(const gchar *key);

/**
 * clawt_agent_config_get_container_limit:
 * @self: a #ClawtAgentConfig
 * @key: an agent-relative limit key, "computer.container.memory"
 * @source: (out) (optional): where the value came from
 * @team_id: (out) (optional) (transfer none) (nullable): the team, when
 *   @source is %CLAWT_SETTING_FROM_TEAM
 *
 * One container limit as this agent has it: its own value, else its
 * team's (`teams[].computer.container.<k>`), else the fleet's
 * (`defaults.container.<k>`). Most specific wins, one key at a time -- a
 * team's memory and an agent's own cpus combine.
 *
 * The one place the three levels are resolved, so the factory that
 * applies the limits, `config validate`, agent.set's check and what
 * `agent show` prints cannot disagree about where a value came from.
 *
 * Returns: (transfer none) (nullable): the value as written, or %NULL
 *   when no level sets it
 */
const gchar *clawt_agent_config_get_container_limit(ClawtAgentConfig    *self,
                                                    const gchar         *key,
                                                    ClawtSettingSource  *source,
                                                    const gchar        **team_id);

/**
 * clawt_config_get_team_container_limit:
 * @self: a #ClawtConfig
 * @team_id: (nullable): a team id
 * @key: an agent-relative limit key, "computer.container.cpus"
 *
 * Returns: (transfer none) (nullable): what the team sets @key to
 */
const gchar *clawt_config_get_team_container_limit(ClawtConfig *self,
                                                   const gchar *team_id,
                                                   const gchar *key);

/**
 * clawt_agent_config_validate_computer:
 * @self: a #ClawtAgentConfig
 * @error: (out) (optional): return location for a #GError
 *
 * Whether this agent's computer could actually work.
 *
 * Only one rule so far, and it earns its place: a VM with no disk image
 * defines, starts and boots nothing.  Provisioning refuses it too, but
 * that is a daemon restart away from the mistake -- far enough that the
 * symptom people report is "the VM was never created", with no visible
 * connection to a field left empty.
 *
 * Called from every path that creates an agent, which is why it is here
 * rather than in any one of them: the daemon's agent.create and the AI
 * designer's commit are separate code, and a rule living in one is a rule
 * the other does not have.
 *
 * Returns: %TRUE if the computer is usable as configured
 */
gboolean clawt_agent_config_validate_computer(ClawtAgentConfig  *self,
                                              GError           **error);

gboolean clawt_agent_config_has_key(ClawtAgentConfig *self,
                                    const gchar      *key);

gboolean clawt_agent_config_set_string(ClawtAgentConfig *self,
                                       const gchar      *key,
                                       const gchar      *value);

/**
 * clawt_agent_config_set_string_list:
 * @self: an agent's configuration
 * @key: a dotted path, relative to the agent
 * @values: (array zero-terminated=1) (nullable): the entries, or %NULL to clear
 *
 * Writes @key as a YAML sequence.
 *
 * clawt_agent_config_set_string() writes a scalar at a dotted path, and
 * the reader refuses anything that is not a sequence -- so setting a
 * list through it was accepted, saved, and then read back as the schema
 * default, with nothing anywhere reporting a problem.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_agent_config_set_string_list(ClawtAgentConfig   *self,
                                            const gchar        *key,
                                            const gchar *const *values);
/**
 * clawt_agent_config_check_text:
 * @key: a dotted path, relative to the agent
 * @text: (nullable): the value as text
 * @error: (out) (optional): why it was refused
 *
 * Whether clawt_agent_config_set_from_string() can write @text at @key:
 * clawt_config_schema_check_text() for its row, and the range of a number
 * that has one.  For a caller that wants to say why.
 *
 * Returns: %TRUE when it can be written
 *
 * Since: 0.104.0
 */
gboolean clawt_agent_config_check_text(const gchar  *key,
                                       const gchar  *text,
                                       GError      **error);
/**
 * clawt_agent_config_set_from_string:
 * @self: an agent's configuration
 * @key: dotted path below the agent, e.g. `computer.host.allow_paths`
 * @value: (nullable): the value as text; comma-separated for a list key
 *
 * Writes @value as whatever the schema says @key is: a sequence for a
 * %CLAWT_SCHEMA_STRING_LIST key, a scalar for anything else.  A flag is
 * written as `true` or `false` whichever word it was given with, and a
 * value clawt_agent_config_check_text() refuses is not written.
 *
 * This is what a caller holding a setting as text wants.
 * clawt_agent_config_set_string() writes a scalar unconditionally, and a
 * list written as a scalar is read back as the schema default -- so the
 * value is accepted, saved, and then quietly not used.
 *
 * Returns: %TRUE on success; %FALSE, with nothing written, otherwise
 */
gboolean clawt_agent_config_set_from_string(ClawtAgentConfig *self,
                                            const gchar      *key,
                                            const gchar      *value);
gboolean clawt_agent_config_set_boolean(ClawtAgentConfig *self,
                                        const gchar      *key,
                                        gboolean          value);
gboolean clawt_agent_config_set_int(ClawtAgentConfig *self,
                                    const gchar      *key,
                                    gint64            value);

/**
 * clawt_agent_config_begin_change:
 * @self: an agent's configuration
 *
 * Takes a copy of everything under this agent, so a change made after it
 * can be undone with clawt_agent_config_rollback_change().
 *
 * Some values are only known to be bad once the whole agent is rendered:
 * a `libreclaw:` passthrough redeclaring a section clawtilla renders
 * itself is the standing example, and it cannot be judged from the value
 * alone.  Writing first and finding out afterwards left the value in
 * clawtilla.yaml with the caller told, accurately, that it had been
 * refused -- which reads as "nothing happened" and is not.
 *
 * Undoing it a key at a time is not enough: writing `libreclaw.ai.x`
 * creates the `libreclaw:` and `ai:` mappings on the way down, and
 * removing only the leaf leaves an empty `ai:` behind, which is the very
 * thing that was refused.  So the whole subtree is copied, comments and
 * all.
 *
 * Not nestable, and every caller must end with either
 * clawt_agent_config_commit_change() or
 * clawt_agent_config_rollback_change().
 */
void clawt_agent_config_begin_change(ClawtAgentConfig *self);

/**
 * clawt_agent_config_commit_change:
 * @self: an agent's configuration
 *
 * Keeps the change and drops the copy taken by
 * clawt_agent_config_begin_change().  Does nothing if no change was
 * begun.
 */
void clawt_agent_config_commit_change(ClawtAgentConfig *self);

/**
 * clawt_agent_config_rollback_change:
 * @self: an agent's configuration
 *
 * Puts the agent back to what clawt_agent_config_begin_change() copied,
 * and drops the copy.  Does nothing if no change was begun.
 */
void clawt_agent_config_rollback_change(ClawtAgentConfig *self);

/**
 * clawt_agent_config_get_workspace:
 * @self: a #ClawtAgentConfig
 *
 * The agent's workspace, defaulting to defaults.workspace_root/<id>.
 *
 * Returns: (transfer full): the expanded path
 */
gchar *clawt_agent_config_get_workspace(ClawtAgentConfig *self);

/**
 * clawt_config_get_default_mounts:
 * @self: a #ClawtConfig
 *
 * The fleet's shared folders: `defaults.mounts`.
 *
 * Applied to every agent whose computer takes mounts -- container,
 * distrobox and VM -- so a directory somebody shares with all their
 * agents is written once rather than copied into every agent block and
 * then forgotten on the next one they create.
 *
 * Read through the same parser as the per-agent list, so the two cannot
 * disagree about what an entry means.
 *
 * Returns: (transfer full) (element-type ClawtMount): the mounts, empty
 *   when none are configured
 */
GPtrArray *clawt_config_get_default_mounts(ClawtConfig *self);

/**
 * clawt_config_add_default_mount:
 * @self: a #ClawtConfig
 * @mount: (transfer none): the mount to add
 *
 * Returns: %TRUE if it was written
 */
gboolean clawt_config_add_default_mount(ClawtConfig *self, ClawtMount *mount);

/**
 * clawt_config_remove_default_mount:
 * @self: a #ClawtConfig
 * @target: the path inside the computer
 *
 * Keyed on the target rather than the source, because the target is
 * what has to be unique.
 *
 * Returns: %TRUE if one was removed
 */
gboolean clawt_config_remove_default_mount(ClawtConfig *self,
                                           const gchar *target);

/**
 * clawt_agent_config_get_mounts:
 * @self: a #ClawtAgentConfig
 *
 * Returns: (transfer full) (element-type ClawtMount): the mounts, in order
 */
GPtrArray *clawt_agent_config_get_mounts(ClawtAgentConfig *self);

/**
 * clawt_agent_config_get_fallbacks:
 * @self: a #ClawtAgentConfig
 *
 * Reads `model.fallbacks`, in order.  An entry missing its provider or
 * its model is left out here and makes the agent a shadow at load, so a
 * caller never sees half an entry.
 *
 * Returns: (transfer full) (element-type ClawtModelFallback): the
 *   fallbacks, empty when there are none
 */
GPtrArray *clawt_agent_config_get_fallbacks(ClawtAgentConfig *self);

/**
 * clawt_agent_config_set_fallbacks:
 * @self: a #ClawtAgentConfig
 * @fallbacks: (nullable) (element-type ClawtModelFallback): the new list;
 *   %NULL or empty removes the key
 *
 * Replaces `model.fallbacks` as a whole.  The list is one ordered thing
 * and every client edits it as one -- add, remove and reorder all end in
 * the same write -- so there is no per-entry setter to fall out of step
 * with it.  Does not check the list: clawt_config_check_fallbacks() does.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_agent_config_set_fallbacks(ClawtAgentConfig *self,
                                          GPtrArray        *fallbacks);

/**
 * clawt_agent_config_add_mount:
 * @self: an agent's configuration
 * @mount: (transfer none): the mount to add
 *
 * Appends one entry to `computer.mounts`.
 *
 * Mounts are the only list an agent's configuration holds, and
 * clawt_agent_config_set_string() cannot express one -- it writes a
 * scalar at a dotted path. Without this the list could be read and never
 * written, so declaring a shared folder meant editing the YAML by hand.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_agent_config_add_mount(ClawtAgentConfig *self,
                                      ClawtMount       *mount);

/**
 * clawt_agent_config_remove_mount:
 * @self: an agent's configuration
 * @target: the path inside the computer
 *
 * Removes the mount with that target.
 *
 * Keyed on the target rather than the source because the target is what
 * has to be unique: two sources cannot occupy one path inside the
 * computer, and validation already refuses that.
 *
 * Returns: %TRUE if one was removed
 */
gboolean clawt_agent_config_remove_mount(ClawtAgentConfig *self,
                                         const gchar      *target);

/**
 * clawt_agent_config_get_env:
 * @self: a #ClawtAgentConfig
 *
 * Returns: (transfer full) (element-type utf8 utf8): environment variables
 */
GHashTable *clawt_agent_config_get_env(ClawtAgentConfig *self);

/**
 * clawt_agent_config_get_credentials:
 * @self: a #ClawtAgentConfig
 *
 * The agent's secret references, unresolved.
 *
 * Returns: (transfer full) (element-type utf8 ClawtSecretRef): the references
 */
GHashTable *clawt_agent_config_get_credentials(ClawtAgentConfig *self);

/**
 * clawt_agent_config_broker_names:
 * @self: a #ClawtAgentConfig
 *
 * The environment the agent's process will be given, by name, for
 * planning what the egress broker takes: every `env:` entry and every
 * credential under the variable it becomes (its key in upper case, as
 * clawt_secret_refs_resolve_credentials() names it).  Values are a
 * placeholder except a `*_BASE_URL`, which the plan reads and which is
 * an address rather than a secret.  Nothing is resolved, so a listing
 * never runs a password manager.
 *
 * The one list render, the status listing and the runtime plan from:
 * render planned from the credentials alone, so an `env:` base URL in
 * cleartext -- which the runtime refuses to broker -- had render delete
 * the credential file as brokered (VENTURE #874).
 *
 * Returns: (transfer full) (element-type utf8 utf8): the names
 */
GHashTable *clawt_agent_config_broker_names(ClawtAgentConfig *self);

/**
 * clawt_agent_config_resolve_credentials:
 * @self: a #ClawtAgentConfig
 * @secrets_dir: (nullable): directory a bare file reference resolves against
 * @timeout_seconds: how long a command backend may take
 * @error: (out) (optional): return location for a #GError
 *
 * Resolves the agent's credentials into environment variables, named
 * after each key in upper case.
 *
 * This is how a provider actually receives its key: `anthropic_api_key`
 * becomes ANTHROPIC_API_KEY in the child's environment.  The values are
 * also written to files by clawt_config_write_agent_files(), for anything
 * that wants a path instead.
 *
 * Returns: (transfer full) (element-type utf8 utf8) (nullable): the
 *   variables, or %NULL if a reference could not be resolved
 */
GHashTable *clawt_agent_config_resolve_credentials(
    ClawtAgentConfig  *self,
    const gchar       *secrets_dir,
    guint              timeout_seconds,
    GError           **error);

/**
 * clawt_secret_refs_resolve_credentials:
 * @credentials: (element-type utf8 ClawtSecretRef): what
 *   clawt_agent_config_get_credentials() returned
 * @secrets_dir: (nullable): directory a bare file reference resolves against
 * @timeout_seconds: how long a command backend may take
 * @error: (out) (optional): return location for a #GError
 *
 * The second half of clawt_agent_config_resolve_credentials(): resolves
 * references already taken from the configuration, touching nothing
 * else, so it may run on a worker thread -- a `command` backend runs a
 * program, and the daemon starts agents on its main context (VENTURE
 * #416).
 *
 * Returns: (transfer full) (element-type utf8 utf8) (nullable): the
 *   variables, or %NULL if a reference could not be resolved
 */
GHashTable *clawt_secret_refs_resolve_credentials(GHashTable   *credentials,
                                                  const gchar  *secrets_dir,
                                                  guint         timeout_seconds,
                                                  GError      **error);

/**
 * clawt_agent_config_get_secret:
 * @self: a #ClawtAgentConfig
 * @key: a dotted path within the agent, e.g. `integrations.matrix.access_token`
 *
 * Reads one secret reference from anywhere in the agent's block, for the
 * places a secret sits beside ordinary settings rather than under
 * `credentials:`.
 *
 * Returns: (transfer full) (nullable): the reference, or %NULL if unset
 */
ClawtSecretRef *clawt_agent_config_get_secret(ClawtAgentConfig *self,
                                              const gchar      *key);

/**
 * clawt_agent_config_get_raw_yaml:
 * @self: a #ClawtAgentConfig
 * @key: a dotted path within the agent
 *
 * Serialises a whole subtree back to YAML, unchanged.
 *
 * This is how `libreclaw:` passthrough works: clawtilla does not model
 * libreclaw's every option, so the subtree is copied across verbatim
 * rather than being flattened through a schema that would silently drop
 * whatever it has not heard of.
 *
 * Returns: (transfer full) (nullable): the YAML, or %NULL if absent
 */
gchar *clawt_agent_config_get_raw_yaml(ClawtAgentConfig *self,
                                       const gchar      *key);

/**
 * clawt_agent_config_is_shadow:
 * @self: a #ClawtAgentConfig
 *
 * Whether this agent's configuration could not be understood.
 *
 * A shadow is listed and explains itself but refuses to run.  It is what
 * lets a config written by a newer clawtilla load in an older one: an
 * unknown computer type disables one agent rather than the daemon.
 *
 * Returns: %TRUE if the agent is a shadow
 */
/**
 * clawt_agent_config_revalidate:
 * @self: a #ClawtAgentConfig
 *
 * Retakes the shadow decision after a setting has changed.
 *
 * The decision is otherwise made once, when the config is loaded -- so
 * `agent set` on the very key an agent was shadowed for wrote the value,
 * reported success, and left the agent disabled with the old reason until
 * somebody restarted the daemon.  On a remote daemon that was not a
 * remedy anyone could reach.
 *
 * A connector token_file is part of that decision. The instance list is
 * built after the first pass over the agents, and the check used to live
 * only on that later pass, so this cleared a socket token_file shadow
 * and answered shadow false for an inline token_file just written
 * (VENTURE #92).
 *
 * Returns: %TRUE if the agent is usable, %FALSE if it is still a shadow
 */
gboolean clawt_agent_config_revalidate(ClawtAgentConfig *self);

gboolean clawt_agent_config_is_shadow(ClawtAgentConfig *self);

/**
 * clawt_agent_config_get_shadow_reason:
 * @self: a #ClawtAgentConfig
 *
 * Returns: (transfer none) (nullable): why the agent is a shadow
 */
const gchar *clawt_agent_config_get_shadow_reason(ClawtAgentConfig *self);

ClawtAgentConfig *clawt_agent_config_ref(ClawtAgentConfig *self);
void              clawt_agent_config_unref(ClawtAgentConfig *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtAgentConfig, clawt_agent_config_unref)

/* ── Integration instances ───────────────────────────────────────── */

/**
 * ClawtIntegrationConfig:
 *
 * One entry from the top-level `integrations:` list.
 *
 * Shaped exactly like #ClawtAgentConfig and for the same reason: a thin
 * handle over the instance's YAML mapping, with typed getters that fall
 * back to the schema, rather than a struct of parsed fields that has to be
 * kept in step with the file.
 *
 * Every getter takes an agent id.  An instance may be handed to more than
 * one agent, and the things that must differ between them -- a Matrix user
 * id, a mailbox, a webhook port -- live under `per_agent`, so "the value of
 * this key" is only ever a question with an answer once you say who is
 * asking.  Passing %NULL asks for the instance's own value, which is what
 * a settings dialog wants and what an agent almost never does.
 */

#define CLAWT_TYPE_INTEGRATION_CONFIG (clawt_integration_config_get_type())

GType clawt_integration_config_get_type(void) G_GNUC_CONST;

ClawtIntegrationConfig *clawt_integration_config_ref(ClawtIntegrationConfig *self);
void                    clawt_integration_config_unref(ClawtIntegrationConfig *self);

/**
 * clawt_integration_config_get_name:
 * @self: a #ClawtIntegrationConfig
 *
 * Returns: (transfer none): the instance's name
 */
const gchar *clawt_integration_config_get_name(ClawtIntegrationConfig *self);

/**
 * clawt_integration_config_get_type_id:
 * @self: a #ClawtIntegrationConfig
 *
 * The `type:` field -- "matrix", "mcp" and so on.
 *
 * Named `type_id` rather than `type` because #GType already owns that
 * spelling on a boxed type.
 *
 * Returns: (transfer none) (nullable): the type id
 */
const gchar *clawt_integration_config_get_type_id(ClawtIntegrationConfig *self);

/**
 * clawt_integration_config_get_enabled:
 * @self: a #ClawtIntegrationConfig
 *
 * Returns: %TRUE if the instance is switched on
 */
gboolean clawt_integration_config_get_enabled(ClawtIntegrationConfig *self);

/**
 * clawt_integration_config_get_scope:
 * @self: a #ClawtIntegrationConfig
 *
 * Returns: which agents it reaches
 */
ClawtScope
clawt_integration_config_get_scope(ClawtIntegrationConfig *self);

/**
 * clawt_integration_config_get_agents:
 * @self: a #ClawtIntegrationConfig
 *
 * The ids named in `agents:`, whatever the scope.
 *
 * Returned even when the scope is `all` or `none`, so that switching scope
 * back to `selected` in a dialog does not lose the selection -- a list
 * that empties itself when you look away is not a list anybody trusts.
 *
 * Returns: (transfer full) (array zero-terminated=1): the ids
 */
GStrv clawt_integration_config_get_agents(ClawtIntegrationConfig *self);

/**
 * clawt_integration_config_covers:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: an agent id
 *
 * Whether this instance is handed to @agent_id, judged on `scope:` and
 * `agents:` alone.
 *
 * This form cannot answer for a `teams:` entry, because it is not told
 * which team the agent is on -- use clawt_integration_config_covers_agent()
 * anywhere an agent's configuration is in hand, which is every caller in
 * the daemon.  This one exists for the question asked about an agent
 * that does not exist yet, which is the point of `scope: all`.
 *
 * It warns when the instance names teams, since the answer it is about
 * to give is knowably incomplete: every production caller used to be
 * this one, and every `teams:` entry reached nobody in silence.
 *
 * Returns: %TRUE if it is enabled and in scope for that agent
 */
gboolean clawt_integration_config_covers(ClawtIntegrationConfig *self,
                                         const gchar            *agent_id);

/**
 * clawt_integration_config_covers_agent:
 * @self: a #ClawtIntegrationConfig
 * @agent: (nullable): the agent's configuration
 *
 * Whether this instance is handed to @agent, reading the agent's team
 * from its own configuration so a `teams:` entry can match.
 *
 * The form to use whenever an agent's configuration is available: it
 * cannot be called without the team, which is the whole of what went
 * wrong with the id-only spelling.
 *
 * Returns: %TRUE if it is enabled and in scope for that agent
 */
gboolean clawt_integration_config_covers_agent(ClawtIntegrationConfig *self,
                                               ClawtAgentConfig       *agent);

/**
 * clawt_integration_config_covers_on_team:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: the agent
 * @team: (nullable): the team that agent is on
 *
 * The same question, told which team the agent is on so a
 * `teams:` entry can answer it.
 *
 * Separate from clawt_integration_config_covers() because most callers
 * have an agent id and no team to hand, and one that passed NULL
 * silently would make every `teams:` entry match nothing -- a scope
 * that is configured, reported as configured, and reaches nobody.
 *
 * Returns: %TRUE if the integration applies to that agent
 */
gboolean clawt_integration_config_covers_on_team(
    ClawtIntegrationConfig *self,
    const gchar            *agent_id,
    const gchar            *team);

/**
 * clawt_config_refresh_broker_connectors:
 * @self: a #ClawtConfig
 *
 * Makes the integration broker's connectors again from the config as it
 * now stands.  They are derived from `broker.*` and every agent's and
 * team's `broker_server`, so an edit to one of those -- an `agent set`
 * that writes the key without a full reload -- calls this, or the daemon
 * would render agents against the connectors the old value made.
 */
void clawt_config_refresh_broker_connectors(ClawtConfig *self);

/**
 * clawt_integration_config_is_managed:
 * @self: a #ClawtIntegrationConfig
 *
 * Whether clawtilla made this instance rather than reading it from the
 * file: the integration broker's per-agent connectors, derived from
 * `broker.*` and `broker_server`.  Such an instance is never saved, and
 * its keys are not edited -- the settings it is derived from are.
 *
 * Returns: %TRUE for a connector the broker made
 */
gboolean clawt_integration_config_is_managed(ClawtIntegrationConfig *self);

/**
 * clawt_integration_config_is_shadow:
 * @self: a #ClawtIntegrationConfig
 *
 * Whether this instance could not be understood.
 *
 * The same treatment a shadow agent gets: an unknown type or a missing
 * name disables one integration and explains itself, rather than stopping
 * the daemon.
 *
 * Returns: %TRUE if it refuses to be used
 */
gboolean clawt_integration_config_is_shadow(ClawtIntegrationConfig *self);

/**
 * clawt_integration_config_get_shadow_reason:
 * @self: a #ClawtIntegrationConfig
 *
 * Returns: (transfer none) (nullable): why it is a shadow
 */
const gchar *
clawt_integration_config_get_shadow_reason(ClawtIntegrationConfig *self);

/**
 * clawt_integration_config_get_string:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: (nullable): whose value to read, or %NULL for the instance's own
 * @key: a key relative to the instance, such as "homeserver"
 *
 * Reads a value, preferring @agent_id's override under `per_agent`, then
 * the instance's own, then the schema default.
 *
 * Returns: (transfer none) (nullable): the value
 */
const gchar *clawt_integration_config_get_string(ClawtIntegrationConfig *self,
                                                 const gchar            *agent_id,
                                                 const gchar            *key);

gboolean clawt_integration_config_get_boolean(ClawtIntegrationConfig *self,
                                              const gchar            *agent_id,
                                              const gchar            *key);

gint64   clawt_integration_config_get_int(ClawtIntegrationConfig *self,
                                          const gchar            *agent_id,
                                          const gchar            *key);

/**
 * clawt_integration_config_get_string_list:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: (nullable): whose value to read
 * @key: a key relative to the instance
 *
 * Returns: (transfer full) (array zero-terminated=1): the values, never %NULL
 */
GStrv    clawt_integration_config_get_string_list(ClawtIntegrationConfig *self,
                                                  const gchar            *agent_id,
                                                  const gchar            *key);

/**
 * clawt_integration_config_get_mapping:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: (nullable): whose value to read
 * @key: a key relative to the instance
 *
 * A free-form mapping such as `env`.
 *
 * Merged rather than replaced when an agent overrides it: an override that
 * silently dropped the keys it did not mention would mean repeating the
 * whole block to change one variable.
 *
 * Returns: (transfer full) (element-type utf8 utf8): the entries
 */
GHashTable *clawt_integration_config_get_mapping(ClawtIntegrationConfig *self,
                                                 const gchar            *agent_id,
                                                 const gchar            *key);

/**
 * clawt_integration_config_get_secret:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: (nullable): whose value to read
 * @key: a key relative to the instance
 *
 * Returns: (transfer full) (nullable): the reference, or %NULL if unset
 */
ClawtSecretRef *clawt_integration_config_get_secret(ClawtIntegrationConfig *self,
                                                    const gchar            *agent_id,
                                                    const gchar            *key);

gboolean clawt_integration_config_has_key(ClawtIntegrationConfig *self,
                                          const gchar            *agent_id,
                                          const gchar            *key);

/**
 * clawt_integration_config_set_string:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: (nullable): whose value to write, or %NULL for the instance's own
 * @key: a key relative to the instance
 * @value: (nullable): the value, or %NULL to unset it
 *
 * Returns: %TRUE if the file changed
 */
gboolean clawt_integration_config_set_string(ClawtIntegrationConfig *self,
                                             const gchar            *agent_id,
                                             const gchar            *key,
                                             const gchar            *value);

gboolean clawt_integration_config_set_boolean(ClawtIntegrationConfig *self,
                                              const gchar            *agent_id,
                                              const gchar            *key,
                                              gboolean                value);

gboolean clawt_integration_config_set_int(ClawtIntegrationConfig *self,
                                          const gchar            *agent_id,
                                          const gchar            *key,
                                          gint64                  value);

/**
 * clawt_integration_config_set_string_list:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: (nullable): whose value to write
 * @key: a key relative to the instance
 * @values: (nullable) (array zero-terminated=1): the values, or %NULL to unset
 *
 * Returns: %TRUE if the file changed
 */
gboolean clawt_integration_config_set_string_list(ClawtIntegrationConfig *self,
                                                  const gchar            *agent_id,
                                                  const gchar            *key,
                                                  const gchar *const     *values);

/**
 * clawt_integration_config_set_secret:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: (nullable): whose value to write
 * @key: a key relative to the instance
 * @backend: which secret backend
 * @locator: (nullable): the file, variable or command, or %NULL to unset
 *
 * Writes a secret *reference*.  There is no way to write a secret's value
 * here, which is the point of the type.
 *
 * Returns: %TRUE if the file changed
 */
gboolean clawt_integration_config_set_secret(ClawtIntegrationConfig *self,
                                             const gchar            *agent_id,
                                             const gchar            *key,
                                             ClawtSecretBackend      backend,
                                             const gchar            *locator);

/**
 * clawt_integration_config_set_scope:
 * @self: a #ClawtIntegrationConfig
 * @scope: who should get it
 * @agents: (nullable) (array zero-terminated=1): ids, for %CLAWT_SCOPE_SELECTED
 *
 * Returns: %TRUE if the file changed
 */
gboolean clawt_integration_config_set_scope(ClawtIntegrationConfig *self,
                                            ClawtScope   scope,
                                            const gchar *const     *agents);

/**
 * clawt_integration_config_set_enabled:
 * @self: a #ClawtIntegrationConfig
 * @enabled: whether it is live
 *
 * Returns: %TRUE if the file changed
 */
gboolean clawt_integration_config_set_enabled(ClawtIntegrationConfig *self,
                                              gboolean                enabled);

/**
 * clawt_integration_config_resolve_env:
 * @self: a #ClawtIntegrationConfig
 * @agent_id: (nullable): whose values to read
 * @key: the mapping key, in practice "env"
 * @secrets_dir: (nullable): where a `{file: ...}` reference is relative to
 * @error: (out) (optional): return location for a #GError
 *
 * A mapping whose values may be literals or secret references, with the
 * references fetched.
 *
 * Separate from clawt_integration_config_get_mapping() because it can
 * fail and because it holds real secrets: the result goes straight into
 * a 0600 file and nowhere else.
 *
 * Returns: (transfer full) (nullable) (element-type utf8 utf8): the
 *   resolved entries, or %NULL on the first that could not be fetched
 */
GHashTable *
clawt_integration_config_resolve_env(ClawtIntegrationConfig  *self,
                                     const gchar             *agent_id,
                                     const gchar             *key,
                                     const gchar             *secrets_dir,
                                     GError                 **error);

/**
 * clawt_integration_config_collect_env: (skip)
 * @self: an instance
 * @agent_id: (nullable): whose per-agent overrides apply
 * @key: the mapping, in practice "env"
 * @refs: (out) (transfer full): variable -> #ClawtSecretRef, unresolved
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_integration_config_resolve_env() without the fetching: the
 * literals, and the references for whoever fetches them -- the render
 * worker, which may run a command to do it (VENTURE #358).
 *
 * Returns: (transfer full) (nullable): variable -> literal value
 */
GHashTable *
clawt_integration_config_collect_env(ClawtIntegrationConfig  *self,
                                     const gchar             *agent_id,
                                     const gchar             *key,
                                     GHashTable             **refs,
                                     GError                 **error);

/**
 * clawt_integration_config_describe_env: (skip)
 * @self: an instance
 * @key: the mapping
 *
 * How a variable of @key is named in an error, before ".NAME".
 *
 * Returns: (transfer full): e.g. "integration 'gh': env"
 */
gchar *clawt_integration_config_describe_env(ClawtIntegrationConfig *self,
                                             const gchar            *key);

/**
 * clawt_integration_config_secret_timeout: (skip)
 * @self: an instance
 *
 * Returns: `secrets.command_timeout_seconds` of its config
 */
guint clawt_integration_config_secret_timeout(ClawtIntegrationConfig *self);

/**
 * clawt_config_get_integrations:
 * @self: a #ClawtConfig
 *
 * Every instance in the file, including shadows.
 *
 * Returns: (transfer none) (element-type ClawtIntegrationConfig): the instances
 */
GPtrArray *clawt_config_get_integrations(ClawtConfig *self);

/**
 * clawt_config_get_integration:
 * @self: a #ClawtConfig
 * @name: (nullable): an instance name
 *
 * Returns: (transfer none) (nullable): the instance, or %NULL
 */
ClawtIntegrationConfig *clawt_config_get_integration(ClawtConfig *self,
                                                     const gchar *name);

/**
 * clawt_config_add_integration:
 * @self: a #ClawtConfig
 * @name: a name unique in the file
 * @type_id: which kind: "matrix", "email", "webhook", "local", "cmacs", "mcp"
 * @error: (out) (optional): return location for a #GError
 *
 * Adds an instance and returns it, ready to have its keys set.
 *
 * As with an agent, this changes the in-memory config only:
 * clawt_config_save() writes it, and the daemon has to reload before
 * anything is handed to an agent.
 *
 * Returns: (transfer none) (nullable): the new instance, or %NULL
 */
ClawtIntegrationConfig *clawt_config_add_integration(ClawtConfig  *self,
                                                     const gchar  *name,
                                                     const gchar  *type_id,
                                                     GError      **error);

/**
 * clawt_config_remove_integration:
 * @self: a #ClawtConfig
 * @name: an instance name
 *
 * Returns: %TRUE if it was there
 */
gboolean clawt_config_remove_integration(ClawtConfig *self,
                                         const gchar *name);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtIntegrationConfig,
                              clawt_integration_config_unref)

/* ── Routines ────────────────────────────────────────────────────── */

/**
 * ClawtRoutine:
 *
 * One entry from the top-level `routines:` list.
 *
 * The same handle shape as #ClawtIntegrationConfig, and for the same
 * reason: typed getters over the entry's own YAML, falling back to the
 * schema, rather than a parsed struct that has to be kept in step with
 * the file.
 */

#define CLAWT_TYPE_ROUTINE (clawt_routine_get_type())

GType clawt_routine_get_type(void) G_GNUC_CONST;

ClawtRoutine *clawt_routine_ref(ClawtRoutine *self);
void          clawt_routine_unref(ClawtRoutine *self);

const gchar *clawt_routine_get_id(ClawtRoutine *self);

const gchar *clawt_routine_get_string(ClawtRoutine *self, const gchar *key);
gboolean     clawt_routine_get_boolean(ClawtRoutine *self, const gchar *key);
gint64       clawt_routine_get_int(ClawtRoutine *self, const gchar *key);
gboolean     clawt_routine_has_key(ClawtRoutine *self, const gchar *key);

gboolean clawt_routine_set_string(ClawtRoutine *self, const gchar *key,
                                  const gchar *value);
gboolean clawt_routine_set_boolean(ClawtRoutine *self, const gchar *key,
                                   gboolean value);
gboolean clawt_routine_set_int(ClawtRoutine *self, const gchar *key,
                               gint64 value);

/**
 * clawt_routine_get_json:
 * @self: a #ClawtRoutine
 * @key: a key inside the routine's mapping
 *
 * The value at @key as JSON, including a mapping or a sequence.  A
 * scalar getter cannot carry `routines.when`.
 *
 * Returns: (transfer full) (nullable): the value, or %NULL when absent
 */
JsonNode *clawt_routine_get_json(ClawtRoutine *self, const gchar *key);

/**
 * clawt_routine_set_json:
 * @self: a #ClawtRoutine
 * @key: a key inside the routine's mapping
 * @value: (nullable): the value to store; %NULL removes the key
 *
 * Returns: %TRUE when the mapping changed
 */
gboolean clawt_routine_set_json(ClawtRoutine *self, const gchar *key,
                                JsonNode *value);

/**
 * clawt_routine_get_interval:
 * @self: a #ClawtRoutine
 *
 * How often its condition is checked, when that is what `every` says and
 * not the schedule: a conditional routine with a readable `every`.
 *
 * Returns: seconds, or 0 when its schedule decides
 */
gint64 clawt_routine_get_interval(ClawtRoutine *self);

/**
 * clawt_routine_get_cron:
 * @self: a #ClawtRoutine
 * @error: (out) (optional): return location for a #GError
 *
 * The cron expression this routine's schedule means.
 *
 * %NULL with no error set for a manual routine: it has no next time,
 * which is an answer rather than a failure to compute one.
 *
 * Returns: (transfer full) (nullable): the expression
 */
gchar *clawt_routine_get_cron(ClawtRoutine *self, GError **error);

/**
 * clawt_config_get_routines:
 * @self: a #ClawtConfig
 *
 * Returns: (transfer none) (element-type ClawtRoutine): the routines
 */
GPtrArray *clawt_config_get_routines(ClawtConfig *self);

/**
 * clawt_config_get_routine:
 * @self: a #ClawtConfig
 * @id: (nullable): a routine id
 *
 * Returns: (transfer none) (nullable): the routine
 */
ClawtRoutine *clawt_config_get_routine(ClawtConfig *self, const gchar *id);

/**
 * clawt_config_add_routine:
 * @self: a #ClawtConfig
 * @id: an id unique in the file
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer none) (nullable): the new routine
 */
ClawtRoutine *clawt_config_add_routine(ClawtConfig  *self,
                                       const gchar  *id,
                                       GError      **error);

gboolean clawt_config_remove_routine(ClawtConfig *self, const gchar *id);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtRoutine, clawt_routine_unref)

/* ── Triggers ────────────────────────────────────────────────────── */

/**
 * ClawtTrigger:
 *
 * One entry from the top-level `triggers:` list.
 *
 * The same handle shape as #ClawtRoutine -- typed getters over the
 * entry's own YAML, falling back to the schema -- with the two getters a
 * routine has no use for: `events` is a list and `secret` is a
 * reference, and writing either as a scalar would be accepted, saved,
 * and read back as the default.
 *
 * What a trigger has *done* is deliberately not here. The endpoint it
 * answers on, whether it has been verified, and every delivery receipt
 * live in #ClawtTriggerStore, because run state in a config file is a
 * file that rewrites itself.
 */

#define CLAWT_TYPE_TRIGGER (clawt_trigger_get_type())

GType clawt_trigger_get_type(void) G_GNUC_CONST;

ClawtTrigger *clawt_trigger_ref(ClawtTrigger *self);
void          clawt_trigger_unref(ClawtTrigger *self);

const gchar *clawt_trigger_get_id(ClawtTrigger *self);

const gchar *clawt_trigger_get_string(ClawtTrigger *self, const gchar *key);
gboolean     clawt_trigger_get_boolean(ClawtTrigger *self, const gchar *key);
gint64       clawt_trigger_get_int(ClawtTrigger *self, const gchar *key);
gboolean     clawt_trigger_has_key(ClawtTrigger *self, const gchar *key);

/**
 * clawt_trigger_get_string_list:
 * @self: a #ClawtTrigger
 * @key: a key below `triggers.`
 *
 * Returns: (transfer full): the list, never %NULL and possibly empty
 */
GStrv clawt_trigger_get_string_list(ClawtTrigger *self, const gchar *key);

/**
 * clawt_trigger_get_secret:
 * @self: a #ClawtTrigger
 * @key: a key below `triggers.`
 *
 * The reference, never the secret. A reference that will not parse is a
 * warning and %NULL, so the trigger goes on authenticating nothing --
 * falling back to "no secret needed" would turn a typo into a public
 * endpoint.
 *
 * Returns: (transfer full) (nullable): the reference
 */
ClawtSecretRef *clawt_trigger_get_secret(ClawtTrigger *self,
                                         const gchar  *key);

/**
 * clawt_trigger_get_provider:
 * @self: a #ClawtTrigger
 *
 * Who this trigger expects to be called by.
 *
 * An unreadable value reads as %CLAWT_TRIGGER_PROVIDER_GENERIC, which is
 * the strictest of the five: it requires a bearer token and understands
 * no forge's headers, so a misspelled provider accepts less rather than
 * more.
 *
 * Returns: the provider
 */
ClawtTriggerProvider clawt_trigger_get_provider(ClawtTrigger *self);

/**
 * clawt_trigger_get_mode:
 * @self: a #ClawtTrigger
 *
 * What a delivery that passed every filter turns into.
 *
 * A value the enum does not have reads as the schema's default, `run`,
 * and clawt_config_load() warns naming it -- never as 0 by accident,
 * although here 0 is also `run`.
 *
 * Returns: the mode
 */
ClawtTriggerMode clawt_trigger_get_mode(ClawtTrigger *self);

/**
 * clawt_trigger_get_match:
 * @self: a #ClawtTrigger
 * @error: (out) (optional): why the filter as written cannot be used
 *
 * The `match:` filter, read and checked.
 *
 * Absent, `null` and `[]` all mean no filter and return an empty array.
 * Anything else that is not a list of at most %CLAWT_TRIGGER_MATCH_MAX
 * `{path, value}` mappings with a usable path and a non-empty value is
 * an error rather than a shorter filter: dropping the pair somebody got
 * wrong would make the filter *wider* than they wrote, and the callers
 * that act on a delivery treat an error as "matches nothing".
 *
 * Returns: (transfer full) (element-type ClawtTriggerMatch) (nullable):
 *   the pairs, or %NULL with @error set
 */
GPtrArray *clawt_trigger_get_match(ClawtTrigger *self, GError **error);

/**
 * clawt_trigger_set_match:
 * @self: a #ClawtTrigger
 * @matches: (nullable) (element-type ClawtTriggerMatch): the pairs, or
 *   %NULL or empty to clear the filter
 *
 * Writes `match:` as a list of mappings.  Clearing removes the key
 * rather than writing an empty list, so a file nobody filtered keeps
 * not mentioning it.  The pairs are written as given; check them with
 * clawt_trigger_match_check() first.
 *
 * Returns: %TRUE if it was written
 */
gboolean clawt_trigger_set_match(ClawtTrigger *self, GPtrArray *matches);

gboolean clawt_trigger_set_string(ClawtTrigger *self, const gchar *key,
                                  const gchar *value);
gboolean clawt_trigger_set_boolean(ClawtTrigger *self, const gchar *key,
                                   gboolean value);
gboolean clawt_trigger_set_int(ClawtTrigger *self, const gchar *key,
                               gint64 value);

/**
 * clawt_trigger_set_string_list:
 * @self: a #ClawtTrigger
 * @key: a key below `triggers.`
 * @values: (nullable) (array zero-terminated=1): the list, or %NULL to unset
 *
 * Returns: %TRUE if it was written
 */
gboolean clawt_trigger_set_string_list(ClawtTrigger       *self,
                                       const gchar        *key,
                                       const gchar *const *values);

/**
 * clawt_trigger_set_secret:
 * @self: a #ClawtTrigger
 * @key: a key below `triggers.`
 * @backend: how it will be resolved
 * @locator: (nullable): the path, variable or command, or %NULL to unset
 *
 * Writes a reference. There is no spelling that writes a secret's value
 * into the config, for the reason #ClawtSecretRef exists.
 *
 * Returns: %TRUE if it was written
 */
gboolean clawt_trigger_set_secret(ClawtTrigger       *self,
                                  const gchar        *key,
                                  ClawtSecretBackend  backend,
                                  const gchar        *locator);

/**
 * clawt_config_get_triggers:
 * @self: a #ClawtConfig
 *
 * Returns: (transfer none) (element-type ClawtTrigger): the triggers
 */
GPtrArray *clawt_config_get_triggers(ClawtConfig *self);

/**
 * clawt_config_get_trigger:
 * @self: a #ClawtConfig
 * @id: a trigger id
 *
 * Returns: (transfer none) (nullable): the trigger
 */
ClawtTrigger *clawt_config_get_trigger(ClawtConfig *self, const gchar *id);

/**
 * clawt_config_add_trigger:
 * @self: a #ClawtConfig
 * @id: an id unique in the file
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer none) (nullable): the new trigger
 */
ClawtTrigger *clawt_config_add_trigger(ClawtConfig  *self,
                                       const gchar  *id,
                                       GError      **error);

gboolean clawt_config_remove_trigger(ClawtConfig *self, const gchar *id);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtTrigger, clawt_trigger_unref)

/**
 * clawt_config_agent_is_in_a_group_room:
 * @self: a #ClawtConfig
 * @agent_id: an agent
 *
 * Whether @agent_id is declared in any room with more than two members.
 *
 * Returns: %TRUE if it is in a group
 */
gboolean clawt_config_agent_is_in_a_group_room(ClawtConfig *self,
                                               const gchar *agent_id);

G_END_DECLS
