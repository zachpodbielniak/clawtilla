/*
 * test-integration-field.c - The form, and that it still describes the config
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The field table exists because both clients were rendering
 * configuration keys straight at people -- `imap_host`, `smtp_port`,
 * `access_token` -- and because the GTK notify editor drew every
 * backend's fields at once, so choosing "Desktop notification" asked for
 * a Matrix homeserver.
 *
 * A table of labels is exactly the thing this codebase has watched drift
 * every time somebody has written one: three key tables, two
 * colour-scheme lists, three integration key lists.  So the interesting
 * tests here are not that the labels read nicely.  They are the ones
 * that fail when the table and the schema stop describing the same
 * software.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"

/*
 * Every key in the table is one the daemon will actually accept.
 *
 * clawt_daemon_apply_integration_fields() walks the schema and applies
 * any payload member whose name is an `integrations.*` leaf.  A field
 * naming anything else is a control somebody fills in, a save that
 * reports success, and a value read from nowhere -- which is the exact
 * shape of half the bugs in this tree's own notes.
 */
static void
test_every_field_is_a_real_config_key(void)
{
    static const gchar *const types[] = {
        "matrix", "email", "webhook", "mcp", "connector", "notify"
    };
    const ClawtSchemaEntry *schema;
    gsize n_entries = 0;
    gsize total = 0;
    gsize t;

    schema = clawt_config_schema_get(&n_entries);
    g_assert_cmpuint(n_entries, >, 0);

    for (t = 0; t < G_N_ELEMENTS(types); t++) {
        const ClawtIntegrationField *list;
        gsize n = 0;
        gsize f;

        list = clawt_integration_fields(types[t], &n);
        total += n;

        for (f = 0; f < n; f++) {
            g_autofree gchar *key =
                g_strdup_printf("integrations.%s", list[f].key);
            gboolean found = FALSE;
            gsize e;

            for (e = 0; e < n_entries; e++) {
                if (g_strcmp0(schema[e].key, key) == 0)
                    found = TRUE;
            }

            if (!found)
                g_error("%s field '%s' is not a config key "
                        "(no schema entry '%s')",
                        types[t], list[f].label, key);
        }
    }

    /*
     * And there were fields to check.  A lookup that returned nothing
     * for every type would pass the walk above without looking at
     * anything -- the shape this suite's floor script exists for, one
     * table down.
     */
    g_assert_cmpuint(total, >, 25);
}

/*
 * Every key an integration type *requires* has something to type it in.
 *
 * ClawtIntegrationInfo.required_keys is what the loader refuses an
 * enabled integration for.  A required key with no field is an
 * integration that cannot be completed from either client -- you would
 * add it, save it, and be told it is invalid with nowhere to fix it.
 */
static void
test_every_required_key_has_a_field(void)
{
    const ClawtIntegrationInfo *types;
    gsize n_types = 0;
    gsize t;

    types = clawt_integration_list(&n_types);

    for (t = 0; t < n_types; t++) {
        gsize k;

        if (types[t].required_keys == NULL)
            continue;

        for (k = 0; types[t].required_keys[k] != NULL; k++) {
            const ClawtIntegrationField *list;
            gsize n = 0;
            gsize f;
            gboolean found = FALSE;

            list = clawt_integration_fields(types[t].id, &n);

            for (f = 0; f < n; f++) {
                if (g_strcmp0(list[f].key, types[t].required_keys[k]) == 0)
                    found = TRUE;
            }

            if (!found)
                g_error("%s requires '%s' and no field asks for it",
                        types[t].id, types[t].required_keys[k]);
        }
    }
}

/*
 * And every credential key is described as a secret.
 *
 * A credential rendered as an ordinary text field is an invitation to
 * paste the credential itself, which is the one thing that must never
 * reach clawtilla.yaml.  The type is what makes a client draw the
 * reference syntax instead, so the two tables have to agree about which
 * keys those are.
 */
static void
test_every_credential_key_is_a_secret_field(void)
{
    const ClawtIntegrationInfo *types;
    gsize n_types = 0;
    gsize t;

    types = clawt_integration_list(&n_types);

    for (t = 0; t < n_types; t++) {
        gsize k;

        if (types[t].credential_keys == NULL)
            continue;

        for (k = 0; types[t].credential_keys[k] != NULL; k++) {
            const ClawtIntegrationField *list;
            gsize n = 0;
            gsize f;
            gboolean found = FALSE;

            list = clawt_integration_fields(types[t].id, &n);

            for (f = 0; f < n; f++) {
                if (g_strcmp0(list[f].key, types[t].credential_keys[k]) != 0)
                    continue;

                found = TRUE;

                if (list[f].kind != CLAWT_FIELD_SECRET)
                    g_error("%s's '%s' holds a credential and is drawn as "
                            "an ordinary field", types[t].id,
                            types[t].credential_keys[k]);
            }

            if (!found)
                g_error("%s takes a credential in '%s' and no field asks "
                        "for it", types[t].id, types[t].credential_keys[k]);
        }
    }
}

/*
 * A secret field's hint says the value is a reference.
 *
 * The daemon never writes a secret's value into the config -- it takes
 * secret_key/secret_backend/secret_locator and nothing else -- so a
 * field that does not say so is one somebody pastes a live token into
 * and watches be silently discarded.
 */
static void
test_a_secret_field_explains_itself(void)
{
    const gchar *const types[] = { "matrix", "email", "notify" };
    gsize t;
    guint secrets = 0;

    for (t = 0; t < G_N_ELEMENTS(types); t++) {
        const ClawtIntegrationField *list;
        gsize n = 0;
        gsize f;

        list = clawt_integration_fields(types[t], &n);

        for (f = 0; f < n; f++) {
            if (list[f].kind != CLAWT_FIELD_SECRET)
                continue;

            secrets++;

            g_assert_nonnull(list[f].hint);
            g_assert_nonnull(strstr(list[f].hint, "env:"));
            g_assert_nonnull(strstr(list[f].hint, "file:"));
        }
    }

    /* And there were some, so the walk above proved something. */
    g_assert_cmpuint(secrets, >=, 3);
}

/*
 * A field's type run is contiguous.
 *
 * clawt_integration_fields() returns a pointer into the table and a
 * count, so a field filed under the wrong heading would silently
 * truncate its type's form -- the count would stop at the interruption
 * and the fields after it would never be drawn.
 */
static void
test_each_type_is_one_run(void)
{
    const gchar *const types[] = {
        "matrix", "email", "webhook", "mcp", "connector", "notify"
    };
    gsize t;

    for (t = 0; t < G_N_ELEMENTS(types); t++) {
        const ClawtIntegrationField *list;
        gsize n = 0;
        gsize f;

        list = clawt_integration_fields(types[t], &n);

        g_assert_cmpuint(n, >, 0);

        for (f = 0; f < n; f++)
            g_assert_cmpstr(list[f].type, ==, types[t]);
    }
}

/*
 * A field that depends on a choice is shown for that choice and no other.
 *
 * This is the whole "inputs which may or may not relate to the
 * integration you are adding" complaint: the old form asked a desktop
 * notification for a Matrix homeserver, a room, an ntfy URL, a token and
 * a command, all at once.
 */
static void
test_a_conditional_field_applies_to_its_choice(void)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;
    guint desktop_fields = 0;
    guint matrix_fields = 0;

    list = clawt_integration_fields("notify", &n);

    for (i = 0; i < n; i++) {
        if (clawt_integration_field_applies(&list[i], "desktop"))
            desktop_fields++;

        if (clawt_integration_field_applies(&list[i], "matrix"))
            matrix_fields++;
    }

    /*
     * A desktop notification needs nothing of its own, so it sees only
     * the fields every backend shares -- and strictly fewer than the
     * Matrix one, which adds a homeserver and a room.
     */
    g_assert_cmpuint(desktop_fields, <, matrix_fields);
    g_assert_cmpuint(desktop_fields, >, 0);

    /* Named, so the counts above cannot drift into meaning nothing. */
    for (i = 0; i < n; i++) {
        if (g_strcmp0(list[i].key, "room") != 0)
            continue;

        g_assert_true(clawt_integration_field_applies(&list[i], "matrix"));
        g_assert_false(clawt_integration_field_applies(&list[i], "desktop"));
        g_assert_false(clawt_integration_field_applies(&list[i], "ntfy"));

        /*
         * And an unresolved value hides it rather than showing it.  The
         * caller is required to pass the *effective* backend, so a NULL
         * here means the caller did not resolve one -- showing every
         * conditional field would be the old bug returning.
         */
        g_assert_false(clawt_integration_field_applies(&list[i], NULL));
    }
}

/*
 * One key can be two fields when it means two things.
 *
 * notify's `url` is an ntfy topic and a Gotify server.  Calling both
 * "URL" with one hint is a form that is accurate and useless, so they
 * are separate entries -- and exactly one of them may apply at a time,
 * or a client would draw two inputs for one key and save whichever it
 * read last.
 */
static void
test_one_key_can_be_two_fields(void)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;
    guint urls = 0;
    guint applying = 0;

    list = clawt_integration_fields("notify", &n);

    for (i = 0; i < n; i++) {
        if (g_strcmp0(list[i].key, "url") != 0)
            continue;

        urls++;

        if (clawt_integration_field_applies(&list[i], "ntfy"))
            applying++;
    }

    g_assert_cmpuint(urls, ==, 2);
    g_assert_cmpuint(applying, ==, 1);
}

/*
 * The apprise backend's two fields, which is all any client draws for
 * it: every client renders notify from this table and none names apprise
 * itself, so these rows are the whole of its form.  The URL is a secret
 * reference (it carries the service's token), required under apprise
 * and nowhere else; the program is optional and shares `command` with
 * the command backend, as a different field.
 */
static void
test_the_apprise_fields_are_drawn(void)
{
    const ClawtIntegrationField *list;
    const ClawtIntegrationField *url = NULL;
    const ClawtIntegrationField *program = NULL;
    gsize n = 0;
    gsize i;

    list = clawt_integration_fields("notify", &n);

    for (i = 0; i < n; i++) {
        if (g_strcmp0(list[i].key, "apprise_url") == 0)
            url = &list[i];
        else if (g_strcmp0(list[i].key, "command") == 0 &&
                 clawt_integration_field_applies(&list[i], "apprise"))
            program = &list[i];
    }

    g_assert_nonnull(url);
    g_assert_cmpint(url->kind, ==, CLAWT_FIELD_SECRET);
    g_assert_true(url->required);
    g_assert_true(clawt_integration_field_applies(url, "apprise"));
    g_assert_false(clawt_integration_field_applies(url, "ntfy"));
    g_assert_false(clawt_integration_field_applies(url, "command"));

    g_assert_nonnull(program);
    g_assert_cmpint(program->kind, ==, CLAWT_FIELD_TEXT);
    g_assert_false(program->required);
    g_assert_false(clawt_integration_field_applies(program, "command"));
}

/*
 * The sentence shown before a type is chosen.
 *
 * It lists only the *unconditionally* required fields: saying a notifier
 * needs a room would be wrong for four of its five backends, and being
 * confidently wrong about what something needs is worse than saying
 * nothing.
 */
static void
test_the_needs_summary_skips_conditional_fields(void)
{
    g_autofree gchar *matrix = clawt_integration_needs_summary("matrix");
    g_autofree gchar *notify = clawt_integration_needs_summary("notify");
    g_autofree gchar *local = clawt_integration_needs_summary("local");

    g_assert_nonnull(matrix);
    g_assert_nonnull(strstr(matrix, "Homeserver"));
    g_assert_nonnull(strstr(matrix, "User ID"));
    g_assert_nonnull(strstr(matrix, "Access token"));

    /*
     * notify's only unconditional requirement is the backend; the room,
     * the topic URL and the command each belong to one of them.
     */
    g_assert_nonnull(notify);
    g_assert_null(strstr(notify, "Room"));
    g_assert_null(strstr(notify, "Topic URL"));
    g_assert_null(strstr(notify, "Command"));

    /* A type that needs nothing says nothing rather than "Needs .". */
    g_assert_null(local);
}

/*
 * Every type the catalogue offers has a name a person would recognise.
 *
 * Walked from clawt_integration_list() rather than from a list here, so
 * a type added later fails this instead of quietly appearing in both
 * clients' pickers as its own lowercase id.
 */
static void
test_every_type_has_a_label(void)
{
    const ClawtIntegrationInfo *types;
    gsize n_types = 0;
    gsize t;

    types = clawt_integration_list(&n_types);
    g_assert_cmpuint(n_types, >, 0);

    for (t = 0; t < n_types; t++) {
        const gchar *label = clawt_integration_type_label(types[t].id);

        g_assert_nonnull(label);
        g_assert_cmpstr(label, !=, "");

        /*
         * Different from the id, which is what says somebody wrote one.
         * The fallback returns the id itself, so this is the assertion
         * that a type was not simply forgotten.
         */
        if (g_strcmp0(label, types[t].id) == 0)
            g_error("integration type '%s' has no human name", types[t].id);
    }
}

/*
 * The events a notifier offers are the ones the type actually has.
 *
 * This is a hand-written list of an option's values, which is the single
 * thing this codebase has watched drift every time -- three key tables,
 * two colour-scheme lists, three integration key lists.  The GTK editor
 * had one of exactly these before, with four entries, and it went stale
 * the moment a fifth event was added: `update` existed, the daemon
 * accepted it, and no client offered it.
 *
 * Walked from the flags type rather than compared against a copy here,
 * so a sixth fails this instead of quietly being unreachable.
 */
static void
test_the_notify_events_are_the_real_ones(void)
{
    g_autoptr(GFlagsClass) klass =
        g_type_class_ref(CLAWT_TYPE_NOTIFY_EVENTS);
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;
    gboolean checked = FALSE;

    list = clawt_integration_fields("notify", &n);

    for (i = 0; i < n; i++) {
        guint offered = 0;
        guint v;

        if (list[i].kind != CLAWT_FIELD_FLAGS)
            continue;

        checked = TRUE;

        /* Every nick the type carries is offered... */
        for (v = 0; v < klass->n_values; v++) {
            const gchar *nick = klass->values[v].value_nick;
            gboolean found = FALSE;
            gsize c;

            for (c = 0; list[i].choices[c] != NULL; c++) {
                if (g_strcmp0(list[i].choices[c], nick) == 0)
                    found = TRUE;
            }

            if (!found)
                g_error("a notifier can be told about '%s' and no client "
                        "offers it", nick);
        }

        /* ...and nothing is offered that the type does not have. */
        for (offered = 0; list[i].choices[offered] != NULL; offered++) {
            guint value = 0;

            if (!clawt_flags_from_nick(CLAWT_TYPE_NOTIFY_EVENTS,
                                       list[i].choices[offered], &value))
                g_error("'%s' is offered as an event and is not one",
                        list[i].choices[offered]);
        }

        g_assert_cmpuint(offered, ==, klass->n_values);

        /* And each has something to call it. */
        for (offered = 0; list[i].choices[offered] != NULL; offered++)
            g_assert_nonnull(list[i].choice_labels[offered]);
    }

    g_assert_true(checked);
}

/*
 * And a notifier's backends are the ones the enum has.
 *
 * Same reasoning as the events above, and the same hazard: this list is
 * what a person picks from, so a backend the daemon grew and the picker
 * did not is one nobody can select -- silently, because a combo with
 * five entries looks exactly like a combo with six.
 */
static void
test_the_notify_backends_are_the_real_ones(void)
{
    g_autoptr(GEnumClass) klass =
        g_type_class_ref(CLAWT_TYPE_NOTIFY_BACKEND);
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;
    gboolean checked = FALSE;

    list = clawt_integration_fields("notify", &n);

    for (i = 0; i < n; i++) {
        guint offered;
        guint v;

        if (g_strcmp0(list[i].key, "backend") != 0)
            continue;

        checked = TRUE;

        for (v = 0; v < klass->n_values; v++) {
            const gchar *nick = klass->values[v].value_nick;
            gboolean found = FALSE;
            gsize c;

            for (c = 0; list[i].choices[c] != NULL; c++) {
                if (g_strcmp0(list[i].choices[c], nick) == 0)
                    found = TRUE;
            }

            if (!found)
                g_error("a notifier can reach you by '%s' and no client "
                        "offers it", nick);
        }

        for (offered = 0; list[i].choices[offered] != NULL; offered++) {
            gint value = 0;

            if (!clawt_enum_from_nick(CLAWT_TYPE_NOTIFY_BACKEND,
                                      list[i].choices[offered], &value))
                g_error("'%s' is offered as a backend and is not one",
                        list[i].choices[offered]);

            g_assert_nonnull(list[i].choice_labels[offered]);
        }

        g_assert_cmpuint(offered, ==, klass->n_values);
    }

    g_assert_true(checked);
}

/*
 * The default of a choice is what the daemon reads when the key is not
 * written: the schema's, or the first value when the schema's belongs to
 * another type (matrix's `backend`).
 *
 * A client has to resolve `when_key` the same way the daemon will, and
 * an instance that has never had a backend written is on the schema
 * default -- so "unset" has to become a real value before anything is
 * compared against it.
 */
static void
test_a_choice_has_a_default(void)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;

    list = clawt_integration_fields("notify", &n);

    for (i = 0; i < n; i++) {
        if (g_strcmp0(list[i].key, "backend") == 0) {
            g_assert_cmpstr(clawt_integration_field_default(&list[i]), ==,
                            "desktop");
        }

        /* Shown from low up, and normal is what an unset one sends at. */
        if (g_strcmp0(list[i].key, "priority") == 0)
            g_assert_cmpstr(clawt_integration_field_default(&list[i]), ==,
                            "normal");

        /* Only a choice has one; a text field would be inventing it. */
        if (list[i].kind == CLAWT_FIELD_TEXT)
            g_assert_null(clawt_integration_field_default(&list[i]));
    }
}

/*
 * An initial value is one of its field's choices.  A value the form
 * cannot show would be written by integration.add and then replaced, by
 * the first save of the editor that opened on it, with whatever the
 * combo fell back to.
 */
/* Checks @type's initial values; returns how many it has. */
static guint
check_initial_values(const gchar *type)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;
    guint initial = 0;

    list = clawt_integration_fields(type, &n);

    for (i = 0; i < n; i++) {
        const gchar *value = clawt_integration_field_initial(&list[i]);
        gboolean found = FALSE;
        gsize c;

        if (value == NULL)
            continue;

        initial++;
        g_assert_true(list[i].kind == CLAWT_FIELD_CHOICE);

        for (c = 0; list[i].choices[c] != NULL; c++) {
            if (g_strcmp0(list[i].choices[c], value) == 0)
                found = TRUE;
        }

        if (!found)
            g_error("%s.%s starts at '%s', which is not one of its choices",
                    list[i].type, list[i].key, value);
    }

    return initial;
}

static void
test_initial_values_are_choices(void)
{
    const ClawtIntegrationInfo *types;
    gsize n_types = 0;
    gsize t;
    guint initial = 0;

    types = clawt_integration_list(&n_types);

    for (t = 0; t < n_types; t++)
        initial += check_initial_values(types[t].id);

    /* A walk that met no initial value has proved nothing. */
    g_assert_cmpuint(initial, >, 0);
}

/*
 * VENTURE #717: a new Matrix integration is on matrix-glib, and one with
 * nothing written still resolves to libsoup -- the two answers the
 * default and the initial value exist to keep apart.
 */
static void
test_matrix_starts_on_matrix_glib(void)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;
    gboolean checked = FALSE;

    list = clawt_integration_fields("matrix", &n);

    for (i = 0; i < n; i++) {
        if (g_strcmp0(list[i].key, "backend") != 0)
            continue;

        checked = TRUE;
        g_assert_cmpstr(clawt_integration_field_initial(&list[i]), ==,
                        "matrix-glib");
        g_assert_cmpstr(clawt_integration_field_default(&list[i]), ==,
                        "libsoup");
    }

    g_assert_true(checked);

    /* Nothing else starts anywhere but its default. */
    list = clawt_integration_fields("notify", &n);
    for (i = 0; i < n; i++)
        g_assert_null(clawt_integration_field_initial(&list[i]));
}

/*
 * An inbox's wake choices are ClawtInboxWake's nicks, every one of them,
 * for both inbox types: a mode added to the enum and not to the form is a
 * mode nobody can pick.
 */
static void
test_inbox_wake_choices_are_the_real_ones(void)
{
    static const gchar *const types[] = { "agentmail", "stalwart", NULL };
    GEnumClass *klass = g_type_class_ref(CLAWT_TYPE_INBOX_WAKE);
    guint t;

    for (t = 0; types[t] != NULL; t++) {
        gsize n = 0;
        const ClawtIntegrationField *fields = clawt_integration_fields(types[t], &n);
        const ClawtIntegrationField *wake = NULL;
        guint i;

        for (i = 0; i < n; i++) {
            if (g_strcmp0(fields[i].key, "wake") == 0)
                wake = &fields[i];
        }
        g_assert_nonnull(wake);
        g_assert_cmpint(wake->kind, ==, CLAWT_FIELD_CHOICE);

        for (i = 0; i < klass->n_values; i++)
            g_assert_true(g_strv_contains(wake->choices,
                                          klass->values[i].value_nick));
        g_assert_cmpuint(g_strv_length((gchar **)wake->choices), ==,
                         klass->n_values);
    }
    g_type_class_unref(klass);
}

/*
 * What a number box holds, as a payload's member: nothing typed is no
 * value -- the default, never 0 -- and what is not a number is refused.
 */
static void
test_an_empty_number_is_no_value(void)
{
    static const struct {
        const gchar *text;
        gboolean     accepted;
        gboolean     is_null;
        gint64       value;
    } cases[] = {
        { NULL,     TRUE,  TRUE,  0 },
        { "",       TRUE,  TRUE,  0 },
        { "  ",     TRUE,  TRUE,  0 },
        { "0",      TRUE,  FALSE, 0 },
        { " 993 ",  TRUE,  FALSE, 993 },
        { "-1",     TRUE,  FALSE, -1 },
        { "993x",   FALSE, FALSE, 0 },
        { "many",   FALSE, FALSE, 0 },
    };
    const ClawtIntegrationField *fields;
    const ClawtIntegrationField *port = NULL;
    gsize n = 0;
    gsize i;

    fields = clawt_integration_fields("email", &n);

    for (i = 0; i < n; i++) {
        if (g_strcmp0(fields[i].key, "imap_port") == 0)
            port = &fields[i];
    }

    g_assert_nonnull(port);
    g_assert_cmpint(port->kind, ==, CLAWT_FIELD_INT);

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(JsonBuilder) builder = json_builder_new();
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) root = NULL;
        JsonObject *object;
        gboolean accepted;

        json_builder_begin_object(builder);
        accepted = clawt_integration_field_add_int(port, builder,
                                                   cases[i].text, &error);
        json_builder_end_object(builder);
        root = json_builder_get_root(builder);
        object = json_node_get_object(root);

        g_assert_true(accepted == cases[i].accepted);

        if (!accepted) {
            g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
            g_assert_nonnull(strstr(error->message, port->label));
            g_assert_false(json_object_has_member(object, "imap_port"));
            continue;
        }

        g_assert_no_error(error);
        g_assert_true(json_object_has_member(object, "imap_port"));
        g_assert_true(json_object_get_null_member(object, "imap_port") ==
                      cases[i].is_null);

        if (!cases[i].is_null)
            g_assert_cmpint(json_object_get_int_member(object, "imap_port"),
                            ==, cases[i].value);
    }
}

/*
 * A form's references, written: one as the three members every daemon
 * reads, a second beside it and not over it, an empty box as nothing.
 */
static void
test_every_reference_is_written(void)
{
    const ClawtIntegrationField *fields;
    const ClawtIntegrationField *secret[2] = { NULL, NULL };
    gsize n = 0;
    gsize i;
    guint found = 0;
    guint filled;

    fields = clawt_integration_fields("agentmail", &n);

    for (i = 0; i < n; i++) {
        if (fields[i].kind == CLAWT_FIELD_SECRET && found < 2)
            secret[found++] = &fields[i];
    }

    g_assert_cmpuint(found, ==, 2);

    for (filled = 0; filled <= 2; filled++) {
        g_autoptr(JsonArray) secrets = json_array_new();
        g_autoptr(JsonBuilder) builder = json_builder_new();
        g_autoptr(JsonNode) root = NULL;
        g_autoptr(GError) error = NULL;
        JsonObject *object;

        for (i = 0; i < 2; i++)
            g_assert_true(clawt_integration_field_add_secret(
                secret[i], secrets,
                i < filled ? "command:pass show a:b" : "", &error));

        g_assert_no_error(error);
        g_assert_false(clawt_integration_field_add_secret(
            secret[0], secrets, "sk-a-value", &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
        g_assert_cmpuint(json_array_get_length(secrets), ==, filled);

        json_builder_begin_object(builder);
        clawt_integration_secrets_write(secrets, builder);
        json_builder_end_object(builder);
        root = json_builder_get_root(builder);
        object = json_node_get_object(root);

        g_assert_true(json_object_has_member(object, "secret_key") ==
                      (filled > 0));
        g_assert_true(json_object_has_member(object, "secrets") ==
                      (filled > 1));

        if (filled > 0) {
            g_assert_cmpstr(json_object_get_string_member(object,
                                                          "secret_key"),
                            ==, secret[0]->key);
            g_assert_cmpstr(json_object_get_string_member(object,
                                                          "secret_backend"),
                            ==, "command");
            g_assert_cmpstr(json_object_get_string_member(object,
                                                          "secret_locator"),
                            ==, "pass show a:b");
        }

        if (filled > 1) {
            JsonArray *more = json_object_get_array_member(object,
                                                           "secrets");

            g_assert_cmpuint(json_array_get_length(more), ==, 1);
            g_assert_cmpstr(json_object_get_string_member(
                                json_array_get_object_element(more, 0),
                                "key"), ==, secret[1]->key);
        }
    }
}

/* A list shown as text and read back is the list it was. */
static void
test_a_list_survives_its_form(void)
{
    static const gchar *const items[] = {
        "plain", "--only=a,b", ",", "ends,", "a\\b", "a\\,b", "C:\\",
        "\\\\host\\share", " led by a space", "trailing ", " ", "two  spaces",
        "^\\d+$", "a\\ b", "gr\xc3\xbc\xc3\x9f, gott"
    };
    g_autoptr(JsonObject) values = json_object_new();
    JsonArray *array = json_array_new();
    g_autofree gchar *text = NULL;
    g_auto(GStrv) back = NULL;
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(items); i++)
        json_array_add_string_element(array, items[i]);
    json_object_set_array_member(values, "args", array);

    text = clawt_integration_field_list_text(values, "args");
    back = clawt_integration_field_split_list(text);

    g_assert_cmpuint(g_strv_length(back), ==, G_N_ELEMENTS(items));
    for (i = 0; i < G_N_ELEMENTS(items); i++)
        g_assert_cmpstr(back[i], ==, items[i]);
}

/* And what a person types still reads as it did, with nothing escaped. */
static void
test_a_typed_list_needs_no_quoting(void)
{
    g_auto(GStrv) typed = clawt_integration_field_split_list(
        " -y,  /srv/a b , ,^\\d+$,x\\,y,");
    g_auto(GStrv) none = clawt_integration_field_split_list(NULL);
    g_autoptr(JsonObject) values = json_object_new();
    g_autofree gchar *absent = clawt_integration_field_list_text(values,
                                                                 "args");
    JsonArray *array = json_array_new();
    g_autofree gchar *shown = NULL;

    g_assert_cmpuint(g_strv_length(typed), ==, 4);
    g_assert_cmpstr(typed[0], ==, "-y");
    g_assert_cmpstr(typed[1], ==, "/srv/a b");
    g_assert_cmpstr(typed[2], ==, "^\\d+$");
    g_assert_cmpstr(typed[3], ==, "x,y");
    g_assert_cmpuint(g_strv_length(none), ==, 0);
    g_assert_cmpstr(absent, ==, "");

    json_array_add_string_element(array, "-y");
    json_array_add_string_element(array, "/srv/a b");
    json_array_add_string_element(array, "^\\d+$");
    json_object_set_array_member(values, "args", array);
    shown = clawt_integration_field_list_text(values, "args");
    g_assert_cmpstr(shown, ==, "-y, /srv/a b, ^\\d+$");
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/integration-field/every-field-is-a-real-config-key",
                    test_every_field_is_a_real_config_key);
    g_test_add_func("/integration-field/every-required-key-has-a-field",
                    test_every_required_key_has_a_field);
    g_test_add_func("/integration-field/every-credential-is-a-secret-field",
                    test_every_credential_key_is_a_secret_field);
    g_test_add_func("/integration-field/a-secret-field-explains-itself",
                    test_a_secret_field_explains_itself);
    g_test_add_func("/integration-field/each-type-is-one-run",
                    test_each_type_is_one_run);
    g_test_add_func("/integration-field/a-conditional-field-applies",
                    test_a_conditional_field_applies_to_its_choice);
    g_test_add_func("/integration-field/one-key-can-be-two-fields",
                    test_one_key_can_be_two_fields);
    g_test_add_func("/integration-field/apprise-fields",
                    test_the_apprise_fields_are_drawn);
    g_test_add_func("/integration-field/needs-summary-skips-conditionals",
                    test_the_needs_summary_skips_conditional_fields);
    g_test_add_func("/integration-field/every-type-has-a-label",
                    test_every_type_has_a_label);
    g_test_add_func("/integration-field/notify-events-are-the-real-ones",
                    test_the_notify_events_are_the_real_ones);
    g_test_add_func("/integration-field/inbox-wake-choices-are-the-real-ones",
                    test_inbox_wake_choices_are_the_real_ones);
    g_test_add_func("/integration-field/notify-backends-are-the-real-ones",
                    test_the_notify_backends_are_the_real_ones);
    g_test_add_func("/integration-field/a-choice-has-a-default",
                    test_a_choice_has_a_default);
    g_test_add_func("/integration-field/initial-values-are-choices",
                    test_initial_values_are_choices);
    g_test_add_func("/integration-field/a-list-survives-its-form",
                    test_a_list_survives_its_form);
    g_test_add_func("/integration-field/a-typed-list-needs-no-quoting",
                    test_a_typed_list_needs_no_quoting);
    g_test_add_func("/integration-field/an-empty-number-is-no-value",
                    test_an_empty_number_is_no_value);
    g_test_add_func("/integration-field/every-reference-is-written",
                    test_every_reference_is_written);
    g_test_add_func("/integration-field/matrix-starts-on-matrix-glib",
                    test_matrix_starts_on_matrix_glib);

    return g_test_run();
}
