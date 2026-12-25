/*
 * clawt-integration-field.h - What to ask somebody adding an integration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * ClawtFieldKind:
 * @CLAWT_FIELD_TEXT: one line of text
 * @CLAWT_FIELD_SECRET: a reference to a credential, never the credential
 * @CLAWT_FIELD_INT: a number
 * @CLAWT_FIELD_BOOLEAN: on or off
 * @CLAWT_FIELD_CHOICE: exactly one of @choices
 * @CLAWT_FIELD_LIST: several values, comma separated
 *   (clawt_integration_field_split_list())
 * @CLAWT_FIELD_FLAGS: any number of @choices, comma separated
 *
 * What kind of control a field wants.
 *
 * Deliberately about the *control* rather than about the schema type it
 * happens to have.  `backend` and `priority` are both strings in the
 * schema and one of them is a fixed set of five while the other is a
 * fixed set of four; `rooms` and `args` are both string lists and one is
 * a set of room ids while the other is a command line.  A client that
 * dispatched on the schema type would draw all four the same way.
 */
typedef enum {
    CLAWT_FIELD_TEXT = 0,
    CLAWT_FIELD_SECRET,
    CLAWT_FIELD_INT,
    CLAWT_FIELD_BOOLEAN,
    CLAWT_FIELD_CHOICE,
    CLAWT_FIELD_LIST,
    CLAWT_FIELD_FLAGS
} ClawtFieldKind;

/**
 * ClawtIntegrationField:
 * @type: the integration type this belongs to
 * @key: the config key, which is also the member name on the wire
 * @label: what to call it in front of a person
 * @hint: (nullable): one short line under it
 * @example: (nullable): a placeholder showing the shape of a real value
 * @kind: which control to draw
 * @choices: (array zero-terminated=1) (nullable): the values, for a
 *   %CLAWT_FIELD_CHOICE or %CLAWT_FIELD_FLAGS
 * @choice_labels: (array zero-terminated=1) (nullable): what to call each
 *   of @choices, in the same order
 * @when_key: (nullable): another field in the same type
 * @when_value: (nullable): the values of @when_key this field applies to,
 *   comma separated
 * @required: whether the integration cannot work without it
 *
 * One thing to ask about, and how to ask it.
 *
 * This exists because both clients were rendering configuration keys
 * straight at people.  The web editor labelled its inputs `imap_host`,
 * `smtp_port`, `access_token` and `user_id` and used the schema's whole
 * documentation paragraph as the placeholder; the GTK notify editor drew
 * every backend's fields at once, so choosing "Desktop notification"
 * still asked for a Matrix homeserver and a room.  Neither is a bug in
 * any one place -- they are what happens when a form is generated from a
 * data model rather than written for the person filling it in.
 *
 * In the library rather than in either client for the usual reason: it
 * is a rule both apply, and two copies of a form's labels is two forms
 * that will eventually disagree about what a field is called.
 *
 * @when_key is the other half of the complaint.  A field that does not
 * apply to what you have chosen is worse than a missing one: it reads as
 * something you have failed to fill in.  Two entries may share a @key
 * with different @when_value -- notify's `url` is a topic under ntfy and
 * a server under Gotify, and calling both "URL" with one hint is how you
 * get a form that is accurate and useless.
 *
 * It is *not* a second copy of the schema.  Every @key here must be a
 * real `integrations.*` schema key -- that is what the daemon accepts --
 * and tests/test-integration-field.c fails if one is not, if a type's
 * required or credential keys have no field, or if a credential key is
 * described as anything but a %CLAWT_FIELD_SECRET.
 */
typedef struct {
    const gchar        *type;
    const gchar        *key;
    const gchar        *label;
    const gchar        *hint;
    const gchar        *example;
    ClawtFieldKind      kind;
    const gchar *const *choices;
    const gchar *const *choice_labels;
    const gchar        *when_key;
    const gchar        *when_value;
    gboolean            required;
} ClawtIntegrationField;

/**
 * clawt_integration_fields:
 * @type: an integration type id
 * @n_fields: (out): how many were returned
 *
 * The fields of one type, in the order they should be asked for.
 *
 * Returns: (array length=n_fields): the fields, or an empty array for a
 *   type that has none of its own
 */
const ClawtIntegrationField *clawt_integration_fields(const gchar *type,
                                                      gsize       *n_fields);

/**
 * clawt_integration_check_value:
 * @type: (nullable): an integration type id
 * @key: a key of it, such as `priority`
 * @value: (nullable): the value as text; a list's comma separated
 * @error: (out) (optional): why it was refused, with what is allowed
 *
 * Whether @value is one the integration would read as what it says.  A
 * key with a fixed set of values takes one of them, the ones this type
 * has; `quiet_hours` takes a range, and the `url` of a `connector` or an
 * `mcp` server a whole http or https address, or for a `connector` a path
 * from the root of its `instance` (clawt_connector_check_url() is the one
 * that knows whether it has any).  Every other key takes anything, and
 * blank is always taken: it means not set.
 *
 * Returns: %TRUE when it is one
 */
gboolean clawt_integration_check_value(const gchar  *type,
                                       const gchar  *key,
                                       const gchar  *value,
                                       GError      **error);

/**
 * clawt_integration_field_applies:
 * @field: a #ClawtIntegrationField
 * @when_value: (nullable): the current value of @field's `when_key`
 *
 * Whether this field is worth showing.
 *
 * @when_value is what the caller read for @field->when_key, already
 * resolved to its effective value -- a notify instance with no `backend`
 * set is on the schema default, and passing %NULL for it would hide
 * every field of the backend it is actually using.
 *
 * Returns: %TRUE when the field applies
 */
gboolean clawt_integration_field_applies(const ClawtIntegrationField *field,
                                         const gchar                 *when_value);

/**
 * clawt_integration_field_default:
 * @field: a #ClawtIntegrationField
 *
 * The value a field has when nothing has been chosen.
 *
 * For a choice, the schema's default for `integrations.<key>` when it is
 * one of @choices, else the first of them; %NULL otherwise.  `integration.list`
 * reports only what is written, so an editor shows this for a key that is
 * absent, and saving it unchanged keeps what the daemon was reading.  Wanted because
 * a client resolving `when_key` has to resolve it the same way the
 * daemon will, and "unset" is not a value either of them uses.
 *
 * Returns: (nullable) (transfer none): the default
 */
const gchar *clawt_integration_field_default(const ClawtIntegrationField *field);

/**
 * clawt_integration_field_flag_default:
 * @field: a #ClawtIntegrationField of kind %CLAWT_FIELD_BOOLEAN
 *
 * Where a switch stands for an integration that does not write @field:
 * the schema's default for `integrations.<key>`, which is what the
 * daemon reads for it (FALSE when the schema has none).
 *
 * An editor's switch is saved whatever it shows, so a switch drawn at
 * the wrong default rewrites the setting on the first save.  The clients
 * disagreed, each with its own constant: GTK and lrg drew an unset flag
 * on and the web client drew it off, so `require_dmarc` (on by default)
 * was turned off by one and `thread_sessions` (off) turned on by the
 * other two.  Since: 0.95.0
 *
 * Returns: the default
 */
gboolean clawt_integration_field_flag_default(const ClawtIntegrationField *field);

/**
 * clawt_integration_field_has_flag:
 * @field: a #ClawtIntegrationField of kind %CLAWT_FIELD_FLAGS
 * @integration: (nullable): the instance as `integration.list` reports it
 * @choice: one of the field's choices
 *
 * Whether @choice is on for this instance: what its own list says, and
 * for one that writes no list the schema's default for
 * `integrations.<key>`, which is what the daemon reads for it.  An empty
 * list is a list: everything off.
 *
 * Returns: %TRUE when @choice is on
 *
 * Since: 0.105.0
 */
gboolean clawt_integration_field_has_flag(const ClawtIntegrationField *field,
                                          JsonObject                  *integration,
                                          const gchar                 *choice);

/**
 * clawt_integration_field_initial:
 * @field: a #ClawtIntegrationField
 *
 * The value a *new* integration is given for @field when the request
 * that creates it names none, or %NULL when a new one is left on
 * clawt_integration_field_default().
 *
 * Not the default.  The default is what an integration with nothing
 * written resolves to, so changing it moves every existing integration;
 * an initial value is written into the new one by `integration.add`, and
 * leaves the old ones as they were.  A Matrix integration's `backend` is
 * the case it exists for: `matrix-glib` for a new one, `libsoup` for one
 * with none written (VENTURE #717).  An editor drawing a form for an
 * integration that does not exist yet shows this rather than the
 * default; one editing an existing integration shows what it holds.
 *
 * Since: 0.94.0
 *
 * Returns: (nullable) (transfer none): the value, one of @field's
 *   choices, or %NULL
 */
const gchar *clawt_integration_field_initial(const ClawtIntegrationField *field);

/**
 * clawt_integration_field_add_int:
 * @field: a #ClawtIntegrationField of kind %CLAWT_FIELD_INT
 * @builder: a #JsonBuilder inside the `integration.*` payload's object
 * @text: (nullable): what the form's box holds
 * @error: (out) (optional): why it was refused
 *
 * Writes @field into an `integration.add` or `integration.update`
 * payload from what somebody typed.
 *
 * An empty box is JSON null, which takes the key out of the integration
 * and so puts it back on its default.  Never 0: every client read an
 * empty box as one, so saving an email integration nobody had changed
 * set both its ports to 0, and saving an agentmail one turned its hourly
 * wake limit into "no limit".  Text that is not a whole number is
 * refused, for the same reason.  Since: 0.102.0
 *
 * Returns: %FALSE with @error set, and nothing written, when @text is
 *   not a whole number
 */
gboolean clawt_integration_field_add_int(const ClawtIntegrationField *field,
                                         JsonBuilder                 *builder,
                                         const gchar                 *text,
                                         GError                     **error);

/**
 * clawt_integration_field_add_secret:
 * @field: a #ClawtIntegrationField of kind %CLAWT_FIELD_SECRET
 * @secrets: the references read from this form so far
 * @text: (nullable): what the form's box holds
 * @error: (out) (optional): why it was refused
 *
 * Reads one secret box of an integration's form into @secrets.
 *
 * What somebody types is a reference -- `env:NAME`, `file:PATH`,
 * `command:...` -- and never the value.  An empty box adds nothing: it
 * means "keep what is set", because clearing one by accident costs an
 * authorization nobody can see the reason for.  Hand @secrets to
 * clawt_integration_secrets_write() once the form has been read.
 * Since: 0.102.0
 *
 * Returns: %FALSE with @error set when @text is not a reference
 */
gboolean clawt_integration_field_add_secret(const ClawtIntegrationField *field,
                                            JsonArray                   *secrets,
                                            const gchar                 *text,
                                            GError                     **error);

/**
 * clawt_integration_secrets_write:
 * @secrets: what clawt_integration_field_add_secret() collected
 * @builder: a #JsonBuilder inside the `integration.*` payload's object
 *
 * Writes every reference in @secrets into an `integration.add` or
 * `integration.update` payload: the first as `secret_key`,
 * `secret_backend` and `secret_locator`, the others in `secrets`.
 *
 * A form writes its secrets through this once, not one at a time.  Those
 * three members describe one secret, so a second one written the same way
 * replaced the first and the daemon never heard of it (VENTURE #1002).
 * Since: 0.102.0
 */
void clawt_integration_secrets_write(JsonArray   *secrets,
                                     JsonBuilder *builder);

/**
 * clawt_integration_needs_summary:
 * @type: an integration type id
 *
 * What somebody will have to supply, as prose: "Needs a homeserver, a
 * user ID and an access token."
 *
 * For the moment *before* a type is chosen, which is where neither
 * client said anything at all -- so picking one was a guess, and finding
 * out what it wanted meant creating it first.
 *
 * Returns: (transfer full) (nullable): the sentence, or %NULL for a type
 *   that needs nothing
 */
gchar *clawt_integration_needs_summary(const gchar *type);

/**
 * clawt_integration_type_label:
 * @type: an integration type id
 *
 * The type's name as a person would say it: "Matrix", "Email", "MCP
 * server".
 *
 * The ids are lowercase config values and both clients were showing them
 * as headings and as the entries of a picker.  `mcp` and `notify` are
 * not words.
 *
 * Returns: (transfer none): the label, or @type itself when it is not a
 *   type this build knows -- a plugin's, most likely, and its own id is
 *   a better answer than a blank
 */
const gchar *clawt_integration_type_label(const gchar *type);

/**
 * clawt_integration_field_list_text:
 * @values: (nullable): an entry of `integration.list`
 * @key: a %CLAWT_FIELD_LIST field's key
 *
 * A list as one line of text, its items separated by commas, for a form
 * to show.  A comma inside an item is written `\,`, so that
 * clawt_integration_field_split_list() gives the same items back: a form
 * saved unchanged changes nothing.
 *
 * Returns: (transfer full): the text, empty when there is no such list
 */
gchar *clawt_integration_field_list_text(JsonObject  *values,
                                         const gchar *key);

/**
 * clawt_integration_field_split_list:
 * @text: (nullable): a list as a person typed it
 *
 * The items of a comma-separated line, without the spaces around them;
 * an item of nothing is left out.  A backslash before a comma, a space
 * or another backslash keeps that character as it is, and before
 * anything else is a backslash.
 *
 * Returns: (transfer full) (array zero-terminated=1): the items
 */
GStrv clawt_integration_field_split_list(const gchar *text);

G_END_DECLS
