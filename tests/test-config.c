/*
 * test-config.c - Loading, reading, writing and validating configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The cases here are the ones that go wrong quietly: a save that eats the
 * user's comments, a typo that falls through to a default, an agent block
 * from a newer version that stops the whole daemon.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#include "clawt-test-util.h"

static const gchar *sample_config =
    "# clawtilla configuration for the test fleet\n"
    "# second header line\n"
    "\n"
    "daemon:\n"
    "  socket: \"/run/test/clawtilla.sock\"   # where clients dial in\n"
    "  # I turned this up while chasing a link problem.\n"
    "  log_level: debug\n"
    "\n"
    "defaults:\n"
    "  model: opus\n"
    "  computer: container\n"
    "\n"
    "agents:\n"
    "  # the one that hands out work\n"
    "  - id: chief\n"
    "    name: \"Chief of Staff\"\n"
    "    chief_of_staff: true\n"
    "  - id: researcher\n"
    "    model:\n"
    "      model: sonnet\n"
    "    computer:\n"
    "      type: container\n"
    "      mounts:\n"
    "        - source: \"/tmp\"\n"
    "          target: \"/work/tmp\"\n"
    "          mode: rw\n"
    "          relabel: shared\n";

static ClawtConfig *
load_sample(void)
{
    g_autoptr(GError) error = NULL;
    ClawtConfig *config = clawt_config_load_from_string(sample_config, &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    return config;
}

/* Values come from the file when it sets them. */
static void
test_reads_configured_values(void)
{
    g_autoptr(ClawtConfig) config = load_sample();

    g_assert_cmpstr(clawt_config_get_string(config, "daemon.socket"),
                    ==, "/run/test/clawtilla.sock");
    g_assert_cmpint(clawt_config_get_enum(config, "daemon.log_level"),
                    ==, CLAWT_LOG_DEBUG);
}

/* And from the schema when it does not. */
static void
test_falls_back_to_schema_defaults(void)
{
    g_autoptr(ClawtConfig) config = load_sample();

    g_assert_false(clawt_config_has_key(config, "orchestration.max_hops"));
    g_assert_cmpint(clawt_config_get_int(config, "orchestration.max_hops"),
                    ==, 8);
    g_assert_cmpint(clawt_config_get_enum(config, "orchestration.mailbox.overflow"),
                    ==, CLAWT_OVERFLOW_REJECT);
}

/*
 * An agent inherits from defaults.* before the schema.  Without that step
 * the `defaults:` section would be decoration.
 */
static void
test_agent_inherits_from_defaults(void)
{
    g_autoptr(ClawtConfig) config = load_sample();
    ClawtAgentConfig *chief = clawt_config_get_agent(config, "chief");
    ClawtAgentConfig *researcher = clawt_config_get_agent(config, "researcher");

    g_assert_nonnull(chief);
    g_assert_nonnull(researcher);

    /* chief says nothing about its model, so it takes the fleet default. */
    g_assert_cmpstr(clawt_agent_config_get_string(chief, "model.model"),
                    ==, "opus");

    /* researcher overrides it. */
    g_assert_cmpstr(clawt_agent_config_get_string(researcher, "model.model"),
                    ==, "sonnet");

    /* And the computer type comes from defaults for both. */
    g_assert_cmpstr(clawt_agent_config_get_string(chief, "computer.type"),
                    ==, "container");
}

/*
 * The case this whole subsystem exists for: saving must not eat the
 * comments.  Both the ones the user wrote and the schema's own.
 */
static void
test_save_preserves_comments(void)
{
    g_autoptr(ClawtConfig) config = load_sample();
    g_autofree gchar *rendered = NULL;

    rendered = clawt_config_to_string(config);
    g_assert_nonnull(rendered);

    g_assert_nonnull(strstr(rendered,
        "# clawtilla configuration for the test fleet"));
    g_assert_nonnull(strstr(rendered, "# second header line"));
    g_assert_nonnull(strstr(rendered, "# where clients dial in"));
    g_assert_nonnull(strstr(rendered,
        "# I turned this up while chasing a link problem."));
    g_assert_nonnull(strstr(rendered, "# the one that hands out work"));
}

/* Writing the file twice must produce the same bytes. */
static void
test_save_is_idempotent(void)
{
    g_autoptr(ClawtConfig) first = load_sample();
    g_autofree gchar *once = clawt_config_to_string(first);
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) second = NULL;
    g_autofree gchar *twice = NULL;

    second = clawt_config_load_from_string(once, &error);
    g_assert_no_error(error);
    twice = clawt_config_to_string(second);

    g_assert_cmpstr(once, ==, twice);
}

/* Values written by the daemon must come back as what they were. */
static void
test_set_and_reload_round_trip(void)
{
    g_autoptr(ClawtConfig) config = load_sample();
    g_autofree gchar *rendered = NULL;
    g_autoptr(ClawtConfig) reloaded = NULL;
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_config_set_boolean(config, "daemon.tcp_enabled", TRUE));
    g_assert_true(clawt_config_set_int(config, "orchestration.max_hops", 3));
    g_assert_true(clawt_config_set_string(config, "defaults.model", "fable"));

    rendered = clawt_config_to_string(config);
    reloaded = clawt_config_load_from_string(rendered, &error);
    g_assert_no_error(error);

    g_assert_true(clawt_config_get_boolean(reloaded, "daemon.tcp_enabled"));
    g_assert_cmpint(clawt_config_get_int(reloaded, "orchestration.max_hops"),
                    ==, 3);
    g_assert_cmpstr(clawt_config_get_string(reloaded, "defaults.model"),
                    ==, "fable");
}

/* A written value carries the schema's documentation with it. */
static void
test_written_value_gets_schema_comment(void)
{
    g_autoptr(ClawtConfig) config = clawt_config_new();
    g_autofree gchar *rendered = NULL;

    clawt_config_set_boolean(config, "daemon.allow_unconfined_host", FALSE);
    rendered = clawt_config_to_string(config);

    g_assert_nonnull(strstr(rendered, "allow_unconfined_host"));
    g_assert_nonnull(strstr(rendered, "confirm_host_control"));
}

static void
test_unset_returns_to_default(void)
{
    g_autoptr(ClawtConfig) config = load_sample();

    g_assert_cmpint(clawt_config_get_enum(config, "daemon.log_level"),
                    ==, CLAWT_LOG_DEBUG);
    g_assert_true(clawt_config_unset(config, "daemon.log_level"));
    g_assert_cmpint(clawt_config_get_enum(config, "daemon.log_level"),
                    ==, CLAWT_LOG_INFO);

    g_assert_false(clawt_config_unset(config, "daemon.log_level"));
}

/* An unknown key is a warning, not a failure: a typo should be visible
 * without stopping the daemon, and a key from a newer version should load. */
static void
test_unknown_key_warns_but_loads(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    GPtrArray *warnings;
    guint i;
    gboolean found = FALSE;

    config = clawt_config_load_from_string(
        "daemon:\n  socket: \"/tmp/x\"\n  invented_option: 1\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    warnings = clawt_config_get_warnings(config);
    for (i = 0; i < warnings->len; i++) {
        if (strstr(g_ptr_array_index(warnings, i), "invented_option") != NULL)
            found = TRUE;
    }

    g_assert_true(found);
}

static void
test_unknown_agent_key_warns(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    GPtrArray *warnings;
    guint i;
    guint autostart = 0;

    config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: party\n"
        "    autostart: 'true'\n"
        "    runtime:\n"
        "      autostart: false\n"
        "    mailbox:\n"
        "      max_depth: 5\n"
        "    persona:\n"
        "      system_prompt: hi\n"
        "    env:\n"
        "      ANY_NAME_AT_ALL: x\n"
        "    libreclaw:\n"
        "      whatever:\n"
        "        nested: 1\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    warnings = clawt_config_get_warnings(config);
    for (i = 0; i < warnings->len; i++) {
        const gchar *warning = g_ptr_array_index(warnings, i);

        g_assert_null(strstr(warning, "max_depth"));
        g_assert_null(strstr(warning, "system_prompt"));
        g_assert_null(strstr(warning, "ANY_NAME_AT_ALL"));
        g_assert_null(strstr(warning, "nested"));

        if (strstr(warning, "'autostart'") != NULL) {
            g_assert_nonnull(strstr(warning, "party"));
            g_assert_nonnull(strstr(warning, "runtime.autostart"));
            autostart++;
        }
    }

    g_assert_cmpuint(autostart, ==, 1);
}

/*
 * A face nobody can draw is a warning naming the agent and the shapes,
 * and the agent is not made a shadow: the setting is cosmetic, and a
 * typo in it must not take an agent out of the fleet.
 */
static void
test_unknown_face_warns(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    GPtrArray *warnings;
    guint i;
    gboolean found = FALSE;

    config = clawt_config_load_from_string(
        "agents:\n  - id: scout\n    face: clowd\n"
        "  - id: fine\n    face: cloud\n", &error);
    g_assert_no_error(error);

    warnings = clawt_config_get_warnings(config);
    for (i = 0; i < warnings->len; i++) {
        const gchar *line = g_ptr_array_index(warnings, i);

        if (strstr(line, "scout") != NULL && strstr(line, "clowd") != NULL &&
            strstr(line, "bloom") != NULL)
            found = TRUE;
        /* the good one is not mentioned */
        g_assert_null(strstr(line, "agent fine"));
    }
    g_assert_true(found);
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "scout")));
}

/*
 * The schema's description of agents.face names every shape, since it
 * is what `clawtilla config describe` and the generated options page
 * show -- a shape added to the table and not to this text is one
 * nobody can discover.
 */
static void
test_face_schema_lists_every_shape(void)
{
    const ClawtSchemaEntry *entry = clawt_config_schema_lookup("agents.face");
    guint i;

    g_assert_nonnull(entry);
    for (i = 0; i < clawt_face_shape_count(); i++)
        g_assert_nonnull(strstr(entry->doc, clawt_face_shape_name((gint)i)));
    g_assert_nonnull(strstr(entry->doc, "initials"));
}

/*
 * An agent's enum that is not one of its values says so, once, naming
 * the agent.  The fleet-wide pass skips agent blocks, so `steer: always`
 * and `computer.start: lazy` loaded in silence and ran as the defaults.
 */
static void
test_agent_enum_typo_warns(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    GPtrArray *warnings;
    guint i;
    guint steer = 0;
    guint start = 0;
    guint good = 0;

    config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: alpha\n"
        "    steer: always\n"
        "    computer:\n"
        "      type: container\n"
        "      start: lazy\n"
        "  - id: beta\n"
        "    steer: all\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    warnings = clawt_config_get_warnings(config);
    for (i = 0; i < warnings->len; i++) {
        const gchar *w = g_ptr_array_index(warnings, i);

        if (strstr(w, "'alpha'") != NULL && strstr(w, "'always'") != NULL &&
            strstr(w, "'steer'") != NULL && strstr(w, "delegator") != NULL)
            steer++;
        if (strstr(w, "'alpha'") != NULL && strstr(w, "'lazy'") != NULL &&
            strstr(w, "on_first_use") != NULL)
            start++;
        if (strstr(w, "'beta'") != NULL && strstr(w, "not a value") != NULL)
            good++;
    }

    g_assert_cmpuint(steer, ==, 1);
    g_assert_cmpuint(start, ==, 1);
    g_assert_cmpuint(good, ==, 0);
}

static void
test_malformed_yaml_is_an_error(void)
{
    static const gchar *bad[] = {
        "daemon:\n\tsocket: x\n",              /* tab indentation */
        "daemon: [unclosed\n",
        "just a scalar\n",                      /* not a mapping */
        NULL
    };
    gsize i;

    for (i = 0; bad[i] != NULL; i++) {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = NULL;

        config = clawt_config_load_from_string(bad[i], &error);

        g_assert_null(config);
        g_assert_nonnull(error);
    }
}

/* An empty file is a working daemon on defaults, not a failure. */
/* How many warnings about calls @text loads with, and that @want is one. */
static guint
call_warnings(const gchar *text, const gchar *want)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(text,
	                                                              &error);
	GPtrArray *warnings;
	gboolean found = want == NULL;
	guint about = 0;
	guint i;

	g_assert_no_error(error);
	warnings = clawt_config_get_warnings(config);
	for (i = 0; i < warnings->len; i++) {
		const gchar *said = g_ptr_array_index(warnings, i);

		about += strstr(said, "calls.") != NULL;
		found = found || strstr(said, want) != NULL;
	}
	g_assert_true(found);
	return about;
}

/* What keeps a call from working is said at load; what works is not. */
static void
test_calls_warn(void)
{
	g_assert_cmpuint(call_warnings("calls:\n  quiet_hours: at night\n",
		"no agent may ring you"), ==, 1);
	g_assert_cmpuint(call_warnings("calls:\n  matrix_user: you\n",
		"no Matrix id"), ==, 1);
	g_assert_cmpuint(call_warnings("agents:\n  - id: chief\n"
		"    calls:\n      mode: realtime\n  - id: kudu\n",
		"agent 'chief': calls.mode is realtime"), ==, 1);
	/* The examples of docs/calls.org and docs/calls-matrix.org. */
	g_assert_cmpuint(call_warnings("calls:\n"
		"  quiet_hours: \"22:00-08:00\"\n"
		"  matrix_user: \"@you:example.org\"\n"
		"  realtime:\n"
		"    service: xai\n"
		"    key: { file: ~/.secrets/xai }\n"
		"    voice: ara\n"
		"    cost_micros_per_minute: 50000\n"
		"agents:\n"
		"  - id: chief\n"
		"    calls:\n"
		"      mode: realtime\n", NULL), ==, 0);
}

static void
test_empty_config_is_valid(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string("", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);
    g_assert_true(clawt_config_validate(config, &error));
    g_assert_cmpstr(clawt_config_get_string(config, "defaults.model"),
                    ==, "sonnet");
}

static void
test_comment_only_config_is_valid(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string("# nothing but a comment\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);
}

/* ── Agents ──────────────────────────────────────────────────────── */

static void
test_agent_list_and_lookup(void)
{
    g_autoptr(ClawtConfig) config = load_sample();

    g_assert_cmpuint(clawt_config_get_agents(config)->len, ==, 2);
    g_assert_nonnull(clawt_config_get_agent(config, "chief"));
    g_assert_null(clawt_config_get_agent(config, "nobody"));
}

/*
 * A scratch agent (0.50.0) copies how an agent runs but none of its
 * roles, has one skill, and is never part of the text that is saved --
 * not even after the file's own agents change.
 */
static void
test_scratch_agent(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: tester\n"
        "    chief_of_staff: true\n"
        "    review_by: operator\n"
        "    skills: [a, b]\n"
        "    model:\n      provider: claude-code\n      model: sonnet\n",
        &error);
    ClawtAgentConfig *copy;
    g_auto(GStrv) skills = NULL;
    g_autofree gchar *text = NULL;

    g_assert_no_error(error);
    copy = clawt_config_add_scratch_agent(config, "skilltest-1", "tester",
                                          "b", "/tmp/nowhere", &error);
    g_assert_no_error(error);
    g_assert_nonnull(copy);
    g_assert_true(clawt_agent_config_is_scratch(copy));
    g_assert_false(clawt_agent_config_is_scratch(
        clawt_config_get_agent(config, "tester")));

    g_assert_cmpstr(clawt_agent_config_get_string(copy, "model.model"), ==,
                    "sonnet");
    g_assert_false(clawt_agent_config_get_boolean(copy, "chief_of_staff"));
    g_assert_null(clawt_agent_config_get_string(copy, "review_by"));
    skills = clawt_agent_config_get_string_list(copy, "skills");
    g_assert_cmpuint(g_strv_length(skills), ==, 1);
    g_assert_cmpstr(skills[0], ==, "b");

    /* the same id twice, or a copy of nobody, is refused */
    g_assert_null(clawt_config_add_scratch_agent(config, "skilltest-1",
                                                 "tester", "b", "/tmp/x",
                                                 &error));
    g_clear_error(&error);
    g_assert_null(clawt_config_add_scratch_agent(config, "skilltest-2",
                                                 "ghost", "b", "/tmp/x",
                                                 &error));
    g_clear_error(&error);

    /* never rendered, and still listed after the file's agents change */
    text = clawt_config_to_string(config);
    g_assert_null(strstr(text, "skilltest-1"));
    g_assert_nonnull(clawt_config_add_agent(config, "other", &error));
    g_assert_nonnull(clawt_config_get_agent(config, "skilltest-1"));

    g_assert_true(clawt_config_remove_scratch_agent(config, "skilltest-1"));
    g_assert_null(clawt_config_get_agent(config, "skilltest-1"));
    g_assert_false(clawt_config_remove_scratch_agent(config, "skilltest-1"));
}

/*
 * A copy made for a skill test never works in the copied agent's own
 * container (VENTURE #1020): the name does not come with it, and what it
 * makes instead goes when it stops.  Everything else about the machine is
 * copied, and one on a shared machine stays on that.
 */
static void
test_a_scratch_agent_has_its_own_container(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "computers:\n"
        "  - id: alpha\n    type: container\n"
        "agents:\n"
        "  - id: boxed\n"
        "    computer:\n"
        "      type: container\n"
        "      container:\n"
        "        name: my-workbench\n"
        "        image: registry.example/tools:1\n"
        "        keep: true\n"
        "  - id: crated\n"
        "    computer:\n"
        "      type: distrobox\n"
        "      distrobox:\n"
        "        name: my-crate\n"
        "  - id: sharer\n"
        "    computer:\n"
        "      use: alpha\n",
        &error);
    ClawtAgentConfig *copy;

    g_assert_no_error(error);

    copy = clawt_config_add_scratch_agent(config, "skilltest-1", "boxed",
                                          "s", "/tmp/nowhere", &error);
    g_assert_no_error(error);
    g_assert_null(clawt_agent_config_get_string(copy,
                                                "computer.container.name"));
    g_assert_cmpstr(clawt_agent_config_get_string(copy,
                                                  "computer.container.image"),
                    ==, "registry.example/tools:1");
    g_assert_false(clawt_agent_config_get_boolean(copy,
                                                  "computer.container.keep"));

    copy = clawt_config_add_scratch_agent(config, "skilltest-2", "crated",
                                          "s", "/tmp/nowhere", &error);
    g_assert_no_error(error);
    g_assert_null(clawt_agent_config_get_string(copy,
                                                "computer.distrobox.name"));
    g_assert_false(clawt_agent_config_get_boolean(copy,
                                                  "computer.distrobox.keep"));

    copy = clawt_config_add_scratch_agent(config, "skilltest-3", "sharer",
                                          "s", "/tmp/nowhere", &error);
    g_assert_no_error(error);
    g_assert_cmpstr(clawt_agent_config_get_string(copy, "computer.use"), ==,
                    "alpha");

    /* A helper's, too; its container is its own and may be kept. */
    copy = clawt_config_add_ephemeral_agent(config, "helper", "crated",
                                            &error);
    g_assert_no_error(error);
    g_assert_null(clawt_agent_config_get_string(copy,
                                                "computer.distrobox.name"));

    /* And the agents themselves are as they were. */
    g_assert_cmpstr(clawt_agent_config_get_string(
                        clawt_config_get_agent(config, "boxed"),
                        "computer.container.name"), ==, "my-workbench");
    g_assert_true(clawt_agent_config_get_boolean(
        clawt_config_get_agent(config, "boxed"), "computer.container.keep"));
}

static void
test_add_and_remove_agent(void)
{
    g_autoptr(ClawtConfig) config = load_sample();
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *added;

    added = clawt_config_add_agent(config, "writer", &error);
    g_assert_no_error(error);
    g_assert_nonnull(added);
    g_assert_cmpstr(clawt_agent_config_get_id(added), ==, "writer");
    g_assert_cmpuint(clawt_config_get_agents(config)->len, ==, 3);

    g_assert_true(clawt_config_remove_agent(config, "writer"));
    g_assert_cmpuint(clawt_config_get_agents(config)->len, ==, 2);
    g_assert_false(clawt_config_remove_agent(config, "writer"));
}

static void
test_duplicate_agent_id_is_refused(void)
{
    g_autoptr(ClawtConfig) config = load_sample();
    g_autoptr(GError) error = NULL;

    g_assert_null(clawt_config_add_agent(config, "chief", &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS);
}

/*
 * Ids become directory names, socket names and SQLite filenames, so the
 * character set is restricted at the door rather than escaped at each use.
 */
static void
test_invalid_agent_ids_are_refused(void)
{
    static const gchar *bad[] = {
        "", "../escape", "has space", "UPPER", "has/slash",
        "-leading-dash", "_leading_underscore", "has.dot", NULL
    };
    g_autoptr(ClawtConfig) config = clawt_config_new();
    gsize i;

    for (i = 0; bad[i] != NULL; i++) {
        g_autoptr(GError) error = NULL;

        g_assert_null(clawt_config_add_agent(config, bad[i], &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    }

    g_assert_false(clawt_is_valid_id(NULL));
    g_assert_true(clawt_is_valid_id("chief-of-staff_2"));
}

/*
 * A well-formed id can still be a name the routing keys on.
 *
 * An agent called "clawtilla" would sign every message as the system --
 * passing the loop guard unmeasured and closing each exchange it lands
 * in -- and one called "user" would read as the operator to
 * is_operator_room().  These are reserved at the door, where the other
 * shape rules already live.
 */
static void
test_reserved_sender_names_are_not_agent_ids(void)
{
    static const gchar *reserved[] = {
        "user", "clawtilla", "routine", "trigger", "rehearsal", NULL
    };
    g_autoptr(ClawtConfig) config = clawt_config_new();
    gsize i;

    for (i = 0; reserved[i] != NULL; i++) {
        g_autoptr(GError) error = NULL;

        g_assert_true(clawt_agent_id_is_reserved(reserved[i]));
        g_assert_null(clawt_config_add_agent(config, reserved[i], &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
        g_assert_nonnull(strstr(error->message, "reserved"));
    }

    g_assert_false(clawt_agent_id_is_reserved("oryx"));
    g_assert_false(clawt_agent_id_is_reserved(NULL));
}

/*
 * Forward compatibility: a config naming something this build has never
 * heard of disables that agent, not the daemon.
 */
static void
test_unknown_computer_type_becomes_shadow(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    ClawtAgentConfig *agent;

    config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: fine\n"
        "  - id: future\n"
        "    computer:\n"
        "      type: quantum-mainframe\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    agent = clawt_config_get_agent(config, "future");
    g_assert_nonnull(agent);
    g_assert_true(clawt_agent_config_is_shadow(agent));
    g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                            "quantum-mainframe"));

    /* The other agent is untouched. */
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "fine")));
}

/*
 * prompt.tools_listing is full or names. Anything else is a shadow with
 * the reason, the same way an unknown computer type is: the listing is
 * what the agent is told it can call, and a typo must not be read as
 * full in silence.
 */
static void
test_unknown_tools_listing_becomes_shadow(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    ClawtAgentConfig *agent;
    const gchar *reason;

    config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: fine\n"
        "    prompt:\n"
        "      tools_listing: names\n"
        "  - id: future\n"
        "    prompt:\n"
        "      tools_listing: verbose\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    agent = clawt_config_get_agent(config, "future");
    g_assert_nonnull(agent);
    g_assert_true(clawt_agent_config_is_shadow(agent));

    reason = clawt_agent_config_get_shadow_reason(agent);
    g_assert_nonnull(strstr(reason, "verbose"));
    g_assert_nonnull(strstr(reason, "prompt.tools_listing"));
    g_assert_nonnull(strstr(reason, "full"));
    g_assert_nonnull(strstr(reason, "names"));

    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "fine")));
}

/* Two chiefs-of-staff would make fleet routing a coin toss. */
static void
test_two_chiefs_of_staff_is_a_shadow(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;

    config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: first\n"
        "    chief_of_staff: true\n"
        "  - id: second\n"
        "    chief_of_staff: true\n", &error);

    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "first")));
    g_assert_true(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "second")));
}

/*
 * A host computer without the confirmation is a shadow, not a quietly
 * downgraded agent.  Silently confining it would be the wrong kind of
 * helpful: the user asked for something the daemon will not do.
 */
static void
test_host_computer_needs_confirmation(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) unconfirmed = NULL;
    g_autoptr(ClawtConfig) confirmed = NULL;

    unconfirmed = clawt_config_load_from_string(
        "agents:\n"
        "  - id: bold\n"
        "    computer:\n"
        "      type: host\n", &error);

    g_assert_true(clawt_agent_config_is_shadow(
        clawt_config_get_agent(unconfirmed, "bold")));
    g_assert_nonnull(strstr(
        clawt_agent_config_get_shadow_reason(
            clawt_config_get_agent(unconfirmed, "bold")),
        "confirm_host_control"));

    confirmed = clawt_config_load_from_string(
        "agents:\n"
        "  - id: bold\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n", &error);

    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(confirmed, "bold")));
}

/*
 * `confine: none` needs the fleet's permission as well as the agent's.
 *
 * daemon.allow_unconfined_host existed, was documented as the second of
 * two deliberate acts, defaulted to false, and gated nothing at all --
 * so one line in one agent block was enough to run unconfined on the
 * real machine, which is the single typo the rule exists to stop.
 */
static void
test_unconfined_host_needs_the_fleet_to_agree(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) refused = NULL;
    g_autoptr(ClawtConfig) allowed = NULL;
    g_autoptr(ClawtConfig) confined = NULL;
    const gchar *agent_block =
        "agents:\n"
        "  - id: bold\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n"
        "        confine: none\n";
    g_autofree gchar *with_permission =
        g_strconcat("daemon:\n"
                    "  allow_unconfined_host: true\n", agent_block, NULL);

    refused = clawt_config_load_from_string(agent_block, &error);
    g_assert_no_error(error);

    g_assert_true(clawt_agent_config_is_shadow(
        clawt_config_get_agent(refused, "bold")));
    g_assert_nonnull(strstr(
        clawt_agent_config_get_shadow_reason(
            clawt_config_get_agent(refused, "bold")),
        "daemon.allow_unconfined_host"));

    allowed = clawt_config_load_from_string(with_permission, &error);
    g_assert_no_error(error);
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(allowed, "bold")));

    /*
     * And the gate is about `none` alone.  Applying it to every host
     * agent would make the fleet key a second confirm_host_control, and
     * a confined host computer is the ordinary case.
     */
    confined = clawt_config_load_from_string(
        "agents:\n"
        "  - id: careful\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n"
        "        confine: bwrap\n", &error);

    g_assert_no_error(error);
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(confined, "careful")));
}

/*
 * The refusal has to name every type this build has, and it did not: it
 * said "none, host, container and vm" for as long as distrobox has
 * existed.  Asserted against the enum rather than against a list here,
 * or this test would be the second copy that goes stale.
 */
static void
test_unknown_computer_type_names_every_type(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GEnumClass) klass = g_type_class_ref(CLAWT_TYPE_COMPUTER_TYPE);
    const gchar *reason;
    guint i;

    config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: future\n"
        "    computer:\n"
        "      type: quantum-mainframe\n", &error);

    g_assert_no_error(error);

    reason = clawt_agent_config_get_shadow_reason(
        clawt_config_get_agent(config, "future"));
    g_assert_nonnull(reason);

    for (i = 0; i < klass->n_values; i++)
        g_assert_nonnull(strstr(reason, klass->values[i].value_nick));
}

/* Does any warning mention @needle? */
static gboolean
warned_about(ClawtConfig *config, const gchar *needle)
{
    GPtrArray *warnings = clawt_config_get_warnings(config);
    guint i;

    for (i = 0; warnings != NULL && i < warnings->len; i++) {
        if (strstr(g_ptr_array_index(warnings, i), needle) != NULL)
            return TRUE;
    }

    return FALSE;
}

/*
 * An option this build does not implement says so when somebody sets it.
 *
 * Both of these are parsed, stored and read by nothing: the MEMORY.md
 * line budget never reaches libreclaw, and the container's network
 * reaches the container object and stops. The failure is not that they
 * are unimplemented, it is that setting one looks exactly like setting
 * one that works.
 *
 * `rooms.max_hops` used to be the third and `routines.jitter_seconds`
 * the fourth; both are enforced now, so both have moved to the cases
 * below. Clearing the flag when an option is implemented is the half of
 * the job that gets forgotten, which is exactly why the warning is
 * asserted on from both directions.
 */
static void
test_an_unimplemented_option_says_so(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;

    config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: chief\n"
        "    memory:\n"
        "      max_lines: 40\n"
        "    computer:\n"
        "      type: container\n"
        "      container:\n"
        "        network: host\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    /* Named with the element it was set on, not just the key. */
    g_assert_true(warned_about(config, "agents.memory.max_lines"));
    g_assert_true(warned_about(config, "chief"));
    g_assert_true(warned_about(config, "agents.computer.container.network"));

    /* And it is still a working config, not a refusal. */
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "chief")));
}

/*
 * And the jitter, which is now read by the runner, says nothing.
 *
 * The other direction of the same rule. `routines.jitter_seconds` was
 * accepted, saved and read by nothing for two releases, and the symptom
 * was that it looked exactly like a very small random offset -- setting
 * it to 300 and watching a routine fire at 09:00 is what a working
 * jitter would also look like on any given morning. Now that
 * clawt_routine_runner_tick() holds a due routine back, the loader must
 * stop telling people it does nothing.
 */
static void
test_an_implemented_jitter_is_quiet(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;

    config = clawt_config_load_from_string(
        "routines:\n"
        "  - id: morning\n"
        "    agent: chief\n"
        "    instructions: say hello\n"
        "    jitter_seconds: 30\n"
        "agents:\n"
        "  - id: chief\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    g_assert_false(warned_about(config, "routines.jitter_seconds"));
}

/*
 * And an option that *is* implemented says nothing.
 *
 * `rooms.max_hops` reached a #ClawtRoom and clawt_room_get_max_hops()
 * had no caller, so every hop in every room was counted against the
 * fleet limit whatever a room declared. Now that the loop guard is
 * given it, the loader must stop telling people it does nothing --
 * a warning that outlives the limitation it describes is the same
 * documentation lie as the paragraph that outlives it, one layer down,
 * and this is the one somebody reads at the moment they set the key.
 */
static void
test_an_implemented_room_limit_is_quiet(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;

    config = clawt_config_load_from_string(
        "rooms:\n"
        "  - id: standup\n"
        "    max_hops: 3\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    g_assert_false(warned_about(config, "rooms.max_hops"));
}

/*
 * `members:` written as one comma-separated value names nobody, and is
 * told so.
 *
 * This is the mistake people make, and every consequence of it was
 * silent and pointed the wrong way.  One member is not three, so the
 * room is not a group, so the require_mention resolver returns FALSE
 * and the room answers *everything* -- a typo turning the mention gate
 * off, which is the opposite of what somebody writing a standup room
 * asked for.  The only visible trace was a sidebar reading "1 members".
 *
 * Asserted on the member list as well as on the warning: a message
 * nobody acts on is still better than an id no agent can ever have
 * being matched against on every message into that room for ever.
 */
static void
test_a_comma_separated_member_list_is_refused(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) rooms = NULL;
    ClawtRoomSpec *spec;

    config = clawt_config_load_from_string(
        "rooms:\n"
        "  - id: standup\n"
        "    members: alice,bob,oryx-research\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    /* Named, with the value quoted and the remedy given. */
    g_assert_true(warned_about(config, "standup"));
    g_assert_true(warned_about(config, "alice,bob,oryx-research"));
    g_assert_true(warned_about(config, "`members:` takes a YAML list"));

    /* And it reaches no room. */
    rooms = clawt_config_get_rooms(config);
    g_assert_cmpuint(rooms->len, ==, 1);

    spec = g_ptr_array_index(rooms, 0);
    g_assert_cmpuint(
        (spec->members != NULL) ? g_strv_length(spec->members) : 0, ==, 0);
}

/*
 * The same three ids written the documented way are three members, and
 * are not warned about.
 *
 * The half of the check that matters: a refusal that also refused the
 * correct spelling would be found by nobody, because the symptom is the
 * same silent one-member room.
 */
static void
test_a_yaml_list_of_members_is_three_members(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) rooms = NULL;
    ClawtRoomSpec *spec;

    config = clawt_config_load_from_string(
        "rooms:\n"
        "  - id: standup\n"
        "    members:\n"
        "      - alice\n"
        "      - bob\n"
        "      - oryx-research\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);
    g_assert_false(warned_about(config, "is ignored"));

    rooms = clawt_config_get_rooms(config);
    spec = g_ptr_array_index(rooms, 0);

    g_assert_cmpuint(g_strv_length(spec->members), ==, 3);
    g_assert_cmpstr(spec->members[2], ==, "oryx-research");

    /*
     * And the routing consequence, which is the other thing the bad
     * spelling silently took away: three members is a group, and a
     * group member does not run under `sender-room`.
     */
    g_assert_true(clawt_config_agent_is_in_a_group_room(config, "bob"));
}

/*
 * A single member written as a plain scalar is still one member.
 *
 * node_to_strv() treats a lone scalar as a list of one on purpose --
 * `allow_paths: /srv/data` is what people write for a key they have
 * only ever seen hold one thing, and refusing it once silently emptied
 * an operator's confinement.  The comma check must not take that with
 * it, so the ordinary one-member room is asserted here rather than left
 * to be noticed.
 */
static void
test_a_lone_member_scalar_is_still_a_member(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) rooms = NULL;
    ClawtRoomSpec *spec;

    config = clawt_config_load_from_string(
        "rooms:\n"
        "  - id: pair\n"
        "    members: alice\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);
    g_assert_false(warned_about(config, "is ignored"));

    rooms = clawt_config_get_rooms(config);
    spec = g_ptr_array_index(rooms, 0);

    g_assert_cmpuint(g_strv_length(spec->members), ==, 1);
    g_assert_cmpstr(spec->members[0], ==, "alice");
}

/*
 * A member id that is merely malformed gets the id rule, not the comma
 * sentence -- being told about YAML lists would send somebody looking
 * at their indentation.
 */
static void
test_a_malformed_member_gets_the_id_rule(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;

    config = clawt_config_load_from_string(
        "rooms:\n"
        "  - id: standup\n"
        "    members:\n"
        "      - Alice\n"
        "      - bob\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    g_assert_true(warned_about(config, "'Alice' is ignored"));
    g_assert_true(warned_about(config, "lowercase letters"));
    g_assert_false(warned_about(config, "YAML list"));

    /* bob is untouched by his neighbour being wrong. */
    {
        g_autoptr(GPtrArray) rooms = clawt_config_get_rooms(config);
        ClawtRoomSpec *spec = g_ptr_array_index(rooms, 0);

        g_assert_cmpuint(g_strv_length(spec->members), ==, 1);
        g_assert_cmpstr(spec->members[0], ==, "bob");
    }
}

/*
 * A config that sets nothing inert must say nothing, or the warning is
 * noise people learn to scroll past.
 */
static void
test_an_ordinary_config_is_quiet(void)
{
    g_autoptr(ClawtConfig) config = load_sample();

    g_assert_false(warned_about(config, "nothing in this build reads"));
    g_assert_false(warned_about(config, "reads back as unset"));
}

/*
 * A comma-separated option written as a YAML list.
 *
 * yaml_node_get_string() answers NULL for a sequence, so every getter
 * falls through to the default and `readers: [chief]` is a permission
 * somebody granted, saved, and silently denied -- the worst outcome
 * available, because there is nothing at all to see.
 */
static void
test_a_scalar_written_as_a_list_warns(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) listed = NULL;
    g_autoptr(ClawtConfig) commas = NULL;

    listed = clawt_config_load_from_string(
        "agents:\n"
        "  - id: keeper\n"
        "    memories:\n"
        "      readers:\n"
        "        - chief\n", &error);

    g_assert_no_error(error);
    g_assert_true(warned_about(listed, "memories.readers"));
    g_assert_true(warned_about(listed, "reads back as unset"));

    /* Which is true: it does. */
    g_assert_null(clawt_agent_config_get_string(
        clawt_config_get_agent(listed, "keeper"), "memories.readers"));

    /* The documented spelling is quiet, and works. */
    commas = clawt_config_load_from_string(
        "agents:\n"
        "  - id: keeper\n"
        "    memories:\n"
        "      readers: \"chief, deputy\"\n", &error);

    g_assert_no_error(error);
    g_assert_false(warned_about(commas, "memories.readers"));
    g_assert_cmpstr(clawt_agent_config_get_string(
        clawt_config_get_agent(commas, "keeper"), "memories.readers"),
        ==, "chief, deputy");
}

static void
test_mounts_are_parsed(void)
{
    g_autoptr(ClawtConfig) config = load_sample();
    ClawtAgentConfig *agent = clawt_config_get_agent(config, "researcher");
    g_autoptr(GPtrArray) mounts = clawt_agent_config_get_mounts(agent);
    ClawtMount *mount;

    g_assert_cmpuint(mounts->len, ==, 1);

    mount = g_ptr_array_index(mounts, 0);
    g_assert_cmpstr(clawt_mount_get_source(mount), ==, "/tmp");
    g_assert_cmpstr(clawt_mount_get_target(mount), ==, "/work/tmp");
    g_assert_cmpint(clawt_mount_get_mode(mount), ==, CLAWT_MOUNT_MODE_RW);
    g_assert_cmpint(clawt_mount_get_relabel(mount), ==, CLAWT_RELABEL_SHARED);
}

/* Two mounts at the same target would have one silently hide the other. */
static void
test_overlapping_mount_targets_are_a_shadow(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;

    config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: clashing\n"
        "    computer:\n"
        "      mounts:\n"
        "        - source: \"/tmp\"\n"
        "          target: \"/work\"\n"
        "        - source: \"/var/tmp\"\n"
        "          target: \"/work\"\n", &error);

    g_assert_true(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "clashing")));
}

static void
test_agent_workspace_defaults_under_root(void)
{
    g_autoptr(ClawtConfig) config = load_sample();
    ClawtAgentConfig *agent = clawt_config_get_agent(config, "chief");
    g_autofree gchar *workspace = clawt_agent_config_get_workspace(agent);

    g_assert_nonnull(workspace);
    g_assert_true(g_str_has_suffix(workspace, "/chief"));
    g_assert_true(g_path_is_absolute(workspace));
}

/* ── Files on disk ───────────────────────────────────────────────── */

/*
 * A save is credited to whoever made it, even when it lands after they
 * have stopped acting: the observer (change notes, revisions) sees the
 * save's own actor, as a deferred IPC reply sees it (VENTURE #247).
 */
static gchar *observed_actor = NULL;
static gchar *observed_via = NULL;
static guint observed_saves = 0;

static void
note_save_actor(ClawtConfig *config, const gchar *text, gpointer data)
{
    (void)config;
    (void)text;
    (void)data;

    g_free(observed_actor);
    g_free(observed_via);
    observed_actor = g_strdup(clawt_change_actor_get());
    observed_via = g_strdup(clawt_change_actor_get_via());
    observed_saves++;
}

static void
test_a_save_landing_late_keeps_its_actor(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-cfg-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;

    g_assert_true(g_file_set_contents(path, sample_config, -1, &error));
    config = clawt_config_load(path, &error);
    g_assert_no_error(error);

    clawt_config_set_save_context(config, g_main_context_default());
    clawt_config_set_save_observer(note_save_actor, NULL);
    observed_saves = 0;

    /* Asked for as alpha via the CLI; landing with nobody acting. */
    clawt_change_actor_push("alpha", "cli");
    clawt_config_set_string(config, "defaults.model", "haiku");
    g_assert_true(clawt_config_save(config, &error));
    clawt_change_actor_pop();
    g_assert_null(clawt_change_actor_get());

    clawt_config_wait_for_saves(config);
    clawt_config_set_save_observer(NULL, NULL);

    g_assert_cmpuint(observed_saves, ==, 1);
    g_assert_cmpstr(observed_actor, ==, "alpha");
    g_assert_cmpstr(observed_via, ==, "cli");
    g_assert_null(clawt_change_actor_get());

    g_clear_pointer(&observed_actor, g_free);
    g_clear_pointer(&observed_via, g_free);
    g_clear_object(&config);
    clawt_test_remove_tree(dir);
}

/*
 * The save worker hands the result back on the save context.  Nothing
 * is iterating that context, so the callback has not run when the file
 * is already the new text, and the next iteration on this thread is
 * what runs it (VENTURE #1153).
 *
 * The context is the global default.  On glib 2.88 a worker whose
 * thread-default is unset treats that as its thread-default, and
 * g_main_context_invoke() then runs the function on the worker when
 * acquire succeeds.  A private context is never that thread-default,
 * so invoke queues and the test would pass on the code it catches.
 */
static gint save_hands_back = 0;

static void
note_save_landed(ClawtConfigSave *save, gpointer data)
{
    gpointer *where = data;

    (void)save;
    g_atomic_pointer_set(where, g_thread_self());
    g_atomic_int_inc(&save_hands_back);
}

static gboolean
save_hand_back_wake(gpointer data)
{
    (void)data;

    return G_SOURCE_CONTINUE;
}

static void
test_a_save_lands_on_the_next_iteration(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-cfg-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    g_autofree gchar *contents = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) saves = NULL;
    GMainContext *context = g_main_context_default();
    gpointer landed_on = NULL;
    GSource *wake;
    gboolean acquirable;
    gint64 deadline;

    g_atomic_int_set(&save_hands_back, 0);
    g_assert_true(g_file_set_contents(path, sample_config, -1, &error));
    config = clawt_config_load(path, &error);
    g_assert_no_error(error);

    /*
     * Not pushed, not acquired, and not iterated until the assertion
     * below.  Owning the context makes invoke queue, which is what the
     * fix does on purpose, so the test would pass on the code it catches.
     * The default context is not unref'd: transfer none, and the config
     * holds the ref set_save_context takes.
     */
    clawt_config_set_save_context(config, context);
    acquirable = g_main_context_acquire(context);
    g_test_message("default context acquirable %d", acquirable);
    if (acquirable)
        g_main_context_release(context);
    g_assert_true(acquirable);
    clawt_config_set_save_delay_for_testing(config, 200);
    g_assert_true(clawt_config_capture_saves(config));
    clawt_config_set_string(config, "defaults.model", "haiku");
    g_assert_true(clawt_config_save(config, &error));
    g_assert_no_error(error);
    saves = clawt_config_take_captured_saves(config);
    g_assert_cmpuint(saves->len, ==, 1);
    clawt_config_save_when_done(g_ptr_array_index(saves, 0),
                                note_save_landed, &landed_on);

    deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    for (;;) {
        g_free(contents);
        contents = NULL;
        if (g_file_get_contents(path, &contents, NULL, NULL) &&
            strstr(contents, "haiku") != NULL)
            break;
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(20 * 1000);
    }

    /* The write returns, then the hand-back.  This covers that call. */
    g_usleep(300 * 1000);
    g_test_message("landed %d on %p (this thread %p) before any iteration",
                   g_atomic_int_get(&save_hands_back),
                   g_atomic_pointer_get(&landed_on),
                   (gpointer)g_thread_self());
    g_assert_cmpint(g_atomic_int_get(&save_hands_back), ==, 0);
    g_assert_true(clawt_config_has_unapplied_saves(config));

    wake = g_timeout_source_new(1000);
    g_source_set_callback(wake, save_hand_back_wake, NULL, NULL);
    g_source_attach(wake, context);
    deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
    while (g_atomic_int_get(&save_hands_back) == 0 &&
           g_get_monotonic_time() < deadline)
        g_main_context_iteration(context, TRUE);
    g_source_destroy(wake);
    g_source_unref(wake);

    g_assert_cmpint(g_atomic_int_get(&save_hands_back), ==, 1);
    g_assert_true(g_atomic_pointer_get(&landed_on) == g_thread_self());
    g_assert_false(clawt_config_has_unapplied_saves(config));

    clawt_config_wait_for_saves(config);
    g_clear_object(&config);
    clawt_test_remove_tree(dir);
}

static gchar *observed_note = NULL;

static void
note_save_note(ClawtConfig *config, const gchar *text, gpointer data)
{
    (void)text;
    (void)data;

    g_free(observed_note);
    observed_note = g_strdup(clawt_config_get_saving_note(config));
}

/*
 * VENTURE #252: a whole new text (an import, a restore) goes through the
 * writer over a hand edit, the observer sees its note, and the copy it
 * replaces refuses saves of its own until it is replaced -- landing
 * after, one would put the old configuration back.
 */
static void
test_a_replacement_text_is_written_and_holds_off_saves(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-cfg-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    g_autofree gchar *replacement = NULL;
    g_autofree gchar *contents = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtConfig) taken_up = NULL;

    g_assert_true(g_file_set_contents(path, sample_config, -1, &error));
    config = clawt_config_load(path, &error);
    g_assert_no_error(error);
    clawt_config_set_save_context(config, g_main_context_default());
    clawt_config_set_save_observer(note_save_note, NULL);

    /* A hand edit the replacement goes over, as a restore always did. */
    g_assert_true(g_file_set_contents(path, "# edited by hand\n", -1,
                                      &error));

    replacement = g_strconcat(sample_config, "# replaced\n", NULL);
    g_assert_true(clawt_config_save_text(config, replacement, "put back",
                                         &error));
    g_assert_no_error(error);

    /* Meanwhile this copy refuses to save itself, and a second text. */
    g_assert_false(clawt_config_save(config, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_CONFLICT);
    g_clear_error(&error);
    g_assert_false(clawt_config_save_text(config, sample_config, NULL,
                                          &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_CONFLICT);
    g_clear_error(&error);

    clawt_config_wait_for_saves(config);
    clawt_config_set_save_observer(NULL, NULL);

    g_assert_cmpstr(observed_note, ==, "put back");
    g_assert_true(g_file_get_contents(path, &contents, NULL, &error));
    g_assert_cmpstr(contents, ==, replacement);

    /* And what replaces this copy reads the text that was written. */
    taken_up = clawt_config_load_as_saved(config, &error);
    g_assert_no_error(error);
    g_assert_nonnull(taken_up);

    g_clear_pointer(&observed_note, g_free);
    g_clear_object(&config);
    clawt_test_remove_tree(dir);
}

/*
 * A text that does not load again is not written, on either path: the
 * daemon would run on and the next start would find a config it cannot
 * read.
 */
static void
test_a_text_that_would_not_load_is_refused(void)
{
    static const gchar *const broken[] = {
        "agents:\n  - id: a\n b: [\n", "- not\n- a mapping\n", NULL
    };
    guint queued;
    guint i;

    for (queued = 0; queued < 2; queued++) {
        for (i = 0; broken[i] != NULL; i++) {
            g_autofree gchar *dir = g_dir_make_tmp("clawt-cfg-XXXXXX", NULL);
            g_autofree gchar *path = g_build_filename(dir, "config.yaml",
                                                      NULL);
            g_autofree gchar *contents = NULL;
            g_autofree gchar *backup = g_strconcat(path, ".bak", NULL);
            g_autoptr(GPtrArray) saves = NULL;
            g_autoptr(GError) error = NULL;
            g_autoptr(ClawtConfig) config = NULL;

            g_assert_true(g_file_set_contents(path, sample_config, -1,
                                              &error));
            config = clawt_config_load(path, &error);
            g_assert_no_error(error);

            if (queued) {
                clawt_config_set_save_context(config,
                                              g_main_context_default());
                clawt_config_capture_saves(config);
                g_assert_true(clawt_config_save_text(config, broken[i], NULL,
                                                     &error));
                saves = clawt_config_take_captured_saves(config);
                clawt_config_wait_for_saves(config);
                g_assert_cmpuint(saves->len, ==, 1);
                g_assert_error(clawt_config_save_get_error(
                                   g_ptr_array_index(saves, 0)),
                               CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE);
            } else {
                g_assert_false(clawt_config_save_text(config, broken[i], NULL,
                                                      &error));
                g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE);
                g_assert_nonnull(strstr(error->message, "nothing was saved"));
            }

            g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
            g_assert_cmpstr(contents, ==, sample_config);
            g_assert_false(g_file_test(backup, G_FILE_TEST_EXISTS));

            g_clear_object(&config);
            clawt_test_remove_tree(dir);
        }
    }
}

/* A config linked into place stays a link, and what it names is written. */
static void
test_a_linked_config_stays_linked(void)
{
    guint queued;

    for (queued = 0; queued < 2; queued++) {
        g_autofree gchar *dir = g_dir_make_tmp("clawt-cfg-XXXXXX", NULL);
        g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
        g_autofree gchar *real = g_build_filename(dir, "dotfiles.yaml", NULL);
        g_autofree gchar *backup = g_strconcat(real, ".bak", NULL);
        g_autofree gchar *contents = NULL;
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = NULL;

        g_assert_true(g_file_set_contents(real, sample_config, -1, &error));
        g_assert_cmpint(symlink("dotfiles.yaml", path), ==, 0);
        config = clawt_config_load(path, &error);
        g_assert_no_error(error);
        if (queued)
            clawt_config_set_save_context(config, g_main_context_default());

        clawt_config_set_string(config, "defaults.model", "haiku");
        g_assert_true(clawt_config_save(config, &error));
        g_assert_no_error(error);
        clawt_config_wait_for_saves(config);

        g_assert_true(g_file_test(path, G_FILE_TEST_IS_SYMLINK));
        g_assert_false(g_file_test(real, G_FILE_TEST_IS_SYMLINK));
        g_assert_true(g_file_get_contents(real, &contents, NULL, &error));
        g_assert_nonnull(strstr(contents, "haiku"));
        g_assert_true(g_file_test(backup, G_FILE_TEST_IS_REGULAR));

        g_clear_object(&config);
        clawt_test_remove_tree(dir);
    }
}

/*
 * A section with nothing under it reads as null, and takes a value: the
 * agent's own and the fleet's, its comment kept.
 */
static void
test_an_empty_section_takes_a_value(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    g_autoptr(ClawtConfig) again = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "# the fleet's\n"
        "defaults:\n"
        "agents:\n"
        "  - id: chief\n"
        "    # how it runs\n"
        "    runtime:\n"
        "    computer: none\n", &error);
    ClawtAgentConfig *agent;

    g_assert_no_error(error);
    agent = clawt_config_get_agent(config, "chief");

    g_assert_true(clawt_agent_config_set_from_string(agent,
                                                     "runtime.autostart",
                                                     "true"));
    g_assert_true(clawt_config_set_string(config, "defaults.model", "haiku"));
    /* A section that is something else is not written over. */
    g_assert_false(clawt_agent_config_set_from_string(agent, "computer.type",
                                                      "host"));

    text = clawt_config_to_string(config);
    g_assert_nonnull(strstr(text, "# how it runs"));
    g_assert_nonnull(strstr(text, "# the fleet's"));
    again = clawt_config_load_from_string(text, &error);
    g_assert_no_error(error);
    g_assert_true(clawt_agent_config_get_boolean(
        clawt_config_get_agent(again, "chief"), "runtime.autostart"));
    g_assert_cmpstr(clawt_config_get_string(again, "defaults.model"), ==,
                    "haiku");
}

static void
test_save_writes_atomically_and_keeps_a_backup(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-cfg-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    g_autofree gchar *backup = g_build_filename(dir, "config.yaml.bak", NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autofree gchar *contents = NULL;
    GStatBuf st;

    g_assert_true(g_file_set_contents(path, sample_config, -1, &error));

    config = clawt_config_load(path, &error);
    g_assert_no_error(error);

    clawt_config_set_string(config, "defaults.model", "haiku");
    g_assert_true(clawt_config_save(config, &error));
    g_assert_no_error(error);

    g_assert_true(g_file_test(backup, G_FILE_TEST_EXISTS));

    g_assert_true(g_file_get_contents(path, &contents, NULL, &error));
    g_assert_nonnull(strstr(contents, "haiku"));
    g_assert_nonnull(strstr(contents, "# where clients dial in"));

    /* A config naming credential locations should not be world-readable. */
    g_assert_cmpint(g_stat(path, &st), ==, 0);
    g_assert_cmpint(st.st_mode & 0077, ==, 0);

    g_unlink(path);
    g_unlink(backup);
    clawt_test_remove_tree(dir);
}

/* A missing file is a fresh config, not an error: requiring the file to
 * exist first would make the very first run impossible. */
static void
test_missing_file_loads_as_defaults(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config =
        clawt_config_load("/nonexistent/clawtilla/config.yaml", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);
    g_assert_cmpstr(clawt_config_get_string(config, "defaults.model"),
                    ==, "sonnet");
}

static void
test_validate_rejects_impossible_values(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;

    config = clawt_config_load_from_string(
        "orchestration:\n  max_hops: 0\n", &error);
    g_assert_nonnull(config);

    g_assert_false(clawt_config_validate(config, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
}

/*
 * checkout.identity and checkout.trailers: the defaults keep the agent's
 * identity and the trailers, and a value either key does not have stops
 * the load naming the key -- falling back to a default would commit
 * under an identity, or with a trailer, the operator turned off.
 */
static void
test_checkout_identity_and_trailers(void)
{
    static const gchar *const bad[] = {
        "checkout:\n  identity: operater\n", "checkout.identity",
        "checkout:\n  trailers: flase\n", "checkout.trailers",
        "checkout:\n  provenance: flase\n", "checkout.provenance",
        "checkout:\n  provenance: 7\n", "checkout.provenance",
        NULL
    };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) defaults = NULL;
    g_autoptr(ClawtConfig) set = NULL;
    guint i;

    defaults = clawt_config_load_from_string("daemon:\n  tailscale: false\n",
                                             &error);
    g_assert_no_error(error);
    g_assert_cmpint(clawt_config_get_enum(defaults, "checkout.identity"), ==,
                    CLAWT_CHECKOUT_IDENTITY_AGENT);
    g_assert_true(clawt_config_get_boolean(defaults, "checkout.trailers"));
    g_assert_true(clawt_config_get_boolean(defaults, "checkout.provenance"));

    set = clawt_config_load_from_string(
        "checkout:\n  identity: operator\n  trailers: false\n", &error);
    g_assert_no_error(error);
    g_assert_cmpint(clawt_config_get_enum(set, "checkout.identity"), ==,
                    CLAWT_CHECKOUT_IDENTITY_OPERATOR);
    g_assert_false(clawt_config_get_boolean(set, "checkout.trailers"));

    for (i = 0; i < 2; i++) {
        g_autoptr(GError) local = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            i == 0 ? "checkout:\n  provenance: false\n"
                   : "checkout:\n  provenance: true\n", &local);

        g_assert_no_error(local);
        g_assert_cmpint(clawt_config_get_boolean(config,
                                                 "checkout.provenance"),
                        ==, i == 1);
    }

    for (i = 0; bad[i] != NULL; i += 2) {
        g_autoptr(GError) local = NULL;
        g_autoptr(ClawtConfig) config =
            clawt_config_load_from_string(bad[i], &local);

        g_assert_null(config);
        g_assert_error(local, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
        g_assert_nonnull(strstr(local->message, bad[i + 1]));
    }
}

/*
 * session.timeout_minutes reaches the agent's own config.yaml, written
 * even at the default -- the same reason as watchdog_timeout_seconds
 * above it: a config that states the value is one somebody can read the
 * answer out of, and -1 has to be rendered explicitly since -1 is what
 * tells libreclaw to never expire the session.
 */
static void
test_session_timeout_minutes_unset_renders_the_default(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n  - id: plain\n", &error);
    GPtrArray *agents;
    g_autofree gchar *rendered = NULL;

    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);

    rendered = clawt_config_render_agent(
        config, g_ptr_array_index(agents, 0),
        "/tmp/s.sock", "/tmp/state", NULL);

    g_assert_nonnull(strstr(rendered, "\n  timeout_minutes: 30\n"));
}

static void
test_session_timeout_minutes_never_expire_renders(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: forever\n"
        "    session:\n"
        "      timeout_minutes: -1\n", &error);
    GPtrArray *agents;
    g_autofree gchar *rendered = NULL;

    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);

    rendered = clawt_config_render_agent(
        config, g_ptr_array_index(agents, 0),
        "/tmp/s.sock", "/tmp/state", NULL);

    g_assert_nonnull(strstr(rendered, "\n  timeout_minutes: -1\n"));
}

static void
test_session_timeout_minutes_positive_value_renders(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: patient\n"
        "    session:\n"
        "      timeout_minutes: 120\n", &error);
    GPtrArray *agents;
    g_autofree gchar *rendered = NULL;

    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);

    rendered = clawt_config_render_agent(
        config, g_ptr_array_index(agents, 0),
        "/tmp/s.sock", "/tmp/state", NULL);

    g_assert_nonnull(strstr(rendered, "\n  timeout_minutes: 120\n"));
}

/*
 * libreclaw's skills are switched on by a key clawtilla does not set, so a
 * rendered `skills: dir:` named a directory nothing reads (VENTURE #1002).
 * test-workspace.c held it to naming the workspace's; which directory it
 * named never mattered.
 */
static void
test_no_libreclaw_skills_directory_is_rendered(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n  - id: plain\n    workspace: /tmp/elsewhere\n", &error);
    g_autofree gchar *rendered = NULL;

    g_assert_no_error(error);
    rendered = clawt_config_render_agent(
        config, clawt_config_get_agent(config, "plain"),
        "/tmp/s.sock", "/tmp/state", &error);
    g_assert_no_error(error);
    g_assert_null(strstr(rendered, "\nskills:"));
    g_assert_null(strstr(rendered, "/skills"));
}

/*
 * 0 and anything below -1 are meaningless to libreclaw's own session
 * manager, which takes only a positive number of minutes or -1
 * (g_return_val_if_fail(timeout_minutes > 0 || timeout_minutes == -1) in
 * lc_session_manager_new()). clawt_config_validate() -- what
 * `clawtilla config validate` and the config.validate IPC call -- is
 * the up-front check; it is not run by the daemon on load or reload, so
 * it alone does not stop a bad value reaching a rendered config.yaml.
 */
static void
test_session_timeout_minutes_validate_rejects_zero_and_below_negative_one(void)
{
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "agents:\n"
            "  - id: zeroed\n"
            "    session:\n"
            "      timeout_minutes: 0\n", &error);

        g_assert_no_error(error);
        g_assert_false(clawt_config_validate(config, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "agents:\n"
            "  - id: too-negative\n"
            "    session:\n"
            "      timeout_minutes: -2\n", &error);

        g_assert_no_error(error);
        g_assert_false(clawt_config_validate(config, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
    }
}

/*
 * clawt_config_validate() is never called by the daemon's own load or
 * reload path, so clawt_config_render_agent() is what actually runs on
 * every path to an agent's config.yaml -- and, like session.routing_mode's
 * sender-room case, it reports a value libreclaw's session manager would
 * refuse and replaces it rather than refusing the whole agent: refusing
 * would shadow it and take it out of the fleet over a setting, and a
 * brand-new agent has no previous config.yaml to fall back on.
 */
static void
test_session_timeout_minutes_render_replaces_zero_and_below_negative_one(void)
{
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "agents:\n"
            "  - id: zeroed\n"
            "    session:\n"
            "      timeout_minutes: 0\n", &error);
        GPtrArray *agents;
        g_autofree gchar *rendered = NULL;

        g_assert_no_error(error);
        agents = clawt_config_get_agents(config);

        g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                              "*session.timeout_minutes*");
        rendered = clawt_config_render_agent(
            config, g_ptr_array_index(agents, 0),
            "/tmp/s.sock", "/tmp/state", &error);
        g_test_assert_expected_messages();

        g_assert_no_error(error);
        g_assert_nonnull(rendered);
        g_assert_nonnull(strstr(rendered, "\n  timeout_minutes: 30\n"));
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "agents:\n"
            "  - id: too-negative\n"
            "    session:\n"
            "      timeout_minutes: -2\n", &error);
        GPtrArray *agents;
        g_autofree gchar *rendered = NULL;

        g_assert_no_error(error);
        agents = clawt_config_get_agents(config);

        g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                              "*session.timeout_minutes*");
        rendered = clawt_config_render_agent(
            config, g_ptr_array_index(agents, 0),
            "/tmp/s.sock", "/tmp/state", &error);
        g_test_assert_expected_messages();

        g_assert_no_error(error);
        g_assert_nonnull(rendered);
        g_assert_nonnull(strstr(rendered, "\n  timeout_minutes: 30\n"));
    }
}

/*
 * session.max_sessions reaches libreclaw: render, write, and read the
 * number back through libreclaw's own parser -- the number its session
 * manager is built with, not a string in a file.
 *
 * clawtilla had no such key, so every agent ran on libreclaw's default
 * of ten whatever its operator wanted, and a chief of staff that speaks
 * in more rooms than that could not be given room for them.
 */
static void
test_session_max_sessions_reaches_libreclaw(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-cfg-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "rendered.yaml", NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: busy\n"
        "    session:\n"
        "      max_sessions: 25\n", &error);
    g_autoptr(LcConfig) parsed = lc_config_new();
    GPtrArray *agents;
    g_autofree gchar *rendered = NULL;

    g_assert_no_error(error);
    g_assert_true(clawt_config_validate(config, &error));
    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);

    rendered = clawt_config_render_agent(
        config, g_ptr_array_index(agents, 0),
        "/tmp/s.sock", "/tmp/state", &error);
    g_assert_no_error(error);
    g_assert_nonnull(rendered);

    g_assert_true(g_file_set_contents(path, rendered, -1, &error));
    g_assert_no_error(error);
    g_assert_true(lc_config_load_from_path(parsed, path, &error));
    g_assert_no_error(error);

    g_assert_cmpint(lc_config_get_max_sessions(parsed), ==, 25);

    clawt_test_remove_tree(dir);
}

/* Unset, the default is stated rather than left to libreclaw. */
static void
test_session_max_sessions_unset_renders_the_default(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n  - id: plain\n", &error);
    GPtrArray *agents;
    g_autofree gchar *rendered = NULL;

    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);

    rendered = clawt_config_render_agent(
        config, g_ptr_array_index(agents, 0),
        "/tmp/s.sock", "/tmp/state", NULL);

    g_assert_nonnull(strstr(rendered, "\n  max_sessions: 10\n"));
}

/*
 * libreclaw's session manager takes only a positive count
 * (g_return_val_if_fail(max_sessions > 0) in lc_session_manager_new()),
 * into a gint.
 */
static void
test_session_max_sessions_validate_rejects_impossible_counts(void)
{
    static const gchar *const values[] = { "0", "-3", "2147483648" };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(values); i++) {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *yaml = g_strdup_printf(
            "agents:\n"
            "  - id: impossible\n"
            "    session:\n"
            "      max_sessions: %s\n", values[i]);
        g_autoptr(ClawtConfig) config =
            clawt_config_load_from_string(yaml, &error);

        g_assert_no_error(error);
        g_assert_false(clawt_config_validate(config, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
        g_assert_nonnull(strstr(error->message, "session.max_sessions"));
    }
}

/*
 * The daemon does not validate on load or reload, so the render is what
 * every path to config.yaml runs -- and, like session.timeout_minutes,
 * it reports an impossible count and states the default instead of
 * refusing the agent.
 */
static void
test_session_max_sessions_render_replaces_impossible_counts(void)
{
    static const gchar *const values[] = { "0", "-3" };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(values); i++) {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *yaml = g_strdup_printf(
            "agents:\n"
            "  - id: impossible\n"
            "    session:\n"
            "      max_sessions: %s\n", values[i]);
        g_autoptr(ClawtConfig) config =
            clawt_config_load_from_string(yaml, &error);
        GPtrArray *agents;
        g_autofree gchar *rendered = NULL;

        g_assert_no_error(error);
        agents = clawt_config_get_agents(config);

        g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                              "*session.max_sessions*");
        rendered = clawt_config_render_agent(
            config, g_ptr_array_index(agents, 0),
            "/tmp/s.sock", "/tmp/state", &error);
        g_test_assert_expected_messages();

        g_assert_no_error(error);
        g_assert_nonnull(rendered);
        g_assert_nonnull(strstr(rendered, "\n  max_sessions: 10\n"));
    }
}

/*
 * An agent block with comments in it and its keys in no particular
 * order: a rollback has to give back the very bytes it started from, so
 * the next save does not rewrite somebody's block.
 */
static const gchar *change_config =
    "agents:\n"
    "  - id: zed\n"
    "    # the one being changed\n"
    "    name: \"Zed\"\n"
    "    model:\n"
    "      model: sonnet   # cheap on purpose\n"
    "    computer:\n"
    "      type: container\n"
    "    chief_of_staff: false\n"
    "  - id: other\n"
    "    name: \"Other\"\n";

/*
 * Rolled back: everything under the agent as it was, byte for byte --
 * a changed value, and the `libreclaw:` and `ai:` mappings a nested key
 * created on the way down, which is what undoing only the leaf would
 * have left behind.
 */
static void
test_agent_change_rollback_restores_the_block(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string(change_config, &error);
    g_autofree gchar *before = NULL;
    g_autofree gchar *changed = NULL;
    g_autofree gchar *after = NULL;
    ClawtAgentConfig *zed;

    g_assert_no_error(error);
    zed = clawt_config_get_agent(config, "zed");
    g_assert_nonnull(zed);
    before = clawt_config_to_string(config);

    clawt_agent_config_begin_change(zed);
    g_assert_true(clawt_agent_config_set_from_string(
        zed, "libreclaw.ai.process_timeout_ms", "3600000"));
    g_assert_true(clawt_agent_config_set_from_string(zed, "model.model",
                                                     "opus"));
    g_assert_true(clawt_agent_config_set_from_string(zed, "name", "Zee"));

    changed = clawt_config_to_string(config);
    g_assert_nonnull(strstr(changed, "process_timeout_ms"));
    g_assert_cmpstr(clawt_agent_config_get_string(zed, "model.model"), ==,
                    "opus");

    clawt_agent_config_rollback_change(zed);

    g_assert_false(clawt_agent_config_has_key(
        zed, "libreclaw.ai.process_timeout_ms"));
    g_assert_cmpstr(clawt_agent_config_get_string(zed, "model.model"), ==,
                    "sonnet");
    g_assert_cmpstr(clawt_agent_config_get_string(zed, "name"), ==, "Zed");

    after = clawt_config_to_string(config);
    g_assert_cmpstr(before, ==, after);
}

/* Committed: the change stays, and a rollback after it has nothing to undo. */
static void
test_agent_change_commit_keeps_it(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string(change_config, &error);
    ClawtAgentConfig *zed;

    g_assert_no_error(error);
    zed = clawt_config_get_agent(config, "zed");

    clawt_agent_config_begin_change(zed);
    g_assert_true(clawt_agent_config_set_from_string(zed, "model.model",
                                                     "opus"));
    clawt_agent_config_commit_change(zed);
    clawt_agent_config_rollback_change(zed);

    g_assert_cmpstr(clawt_agent_config_get_string(zed, "model.model"), ==,
                    "opus");
}

/* No change begun: commit and rollback both leave the agent alone. */
static void
test_agent_change_without_begin_is_nothing(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string(change_config, &error);
    ClawtAgentConfig *zed;

    g_assert_no_error(error);
    zed = clawt_config_get_agent(config, "zed");

    g_assert_true(clawt_agent_config_set_from_string(zed, "model.model",
                                                     "opus"));
    clawt_agent_config_rollback_change(zed);
    clawt_agent_config_commit_change(zed);

    g_assert_cmpstr(clawt_agent_config_get_string(zed, "model.model"), ==,
                    "opus");
}

/*
 * A second begin starts again from where the agent is then: a rollback
 * undoes only what came after it.
 */
static void
test_agent_change_begin_again_starts_over(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string(change_config, &error);
    ClawtAgentConfig *zed;

    g_assert_no_error(error);
    zed = clawt_config_get_agent(config, "zed");

    clawt_agent_config_begin_change(zed);
    g_assert_true(clawt_agent_config_set_from_string(zed, "model.model",
                                                     "opus"));
    clawt_agent_config_begin_change(zed);
    g_assert_true(clawt_agent_config_set_from_string(zed, "name", "Zee"));
    clawt_agent_config_rollback_change(zed);

    g_assert_cmpstr(clawt_agent_config_get_string(zed, "model.model"), ==,
                    "opus");
    g_assert_cmpstr(clawt_agent_config_get_string(zed, "name"), ==, "Zed");
}

/*
 * The rollback touches only its own agent: the agent next to it, changed
 * in the meantime, keeps its change.
 */
static void
test_agent_change_rollback_leaves_other_agents(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string(change_config, &error);
    ClawtAgentConfig *zed;
    ClawtAgentConfig *other;

    g_assert_no_error(error);
    zed = clawt_config_get_agent(config, "zed");
    other = clawt_config_get_agent(config, "other");

    clawt_agent_config_begin_change(zed);
    g_assert_true(clawt_agent_config_set_from_string(zed, "name", "Zee"));
    g_assert_true(clawt_agent_config_set_from_string(other, "name",
                                                     "Another"));
    clawt_agent_config_rollback_change(zed);

    g_assert_cmpstr(clawt_agent_config_get_string(zed, "name"), ==, "Zed");
    g_assert_cmpstr(clawt_agent_config_get_string(other, "name"), ==,
                    "Another");
}

/*
 * The three session limits that bound the line of messages waiting for a
 * session slot and the parked conversations: key (clawtilla and libreclaw
 * spell it the same), the default libreclaw uses, and a value that is not
 * the default.
 */
static const struct {
    const gchar *key;
    gint         fallback;
    gint         set;
} session_limit_keys[] = {
    { "max_wait_queue_depth", 32, 7 },
    { "max_queue_wait_seconds", 300, 45 },
    { "max_parked", 0, 12 }
};

/*
 * Each key reaches libreclaw: render, write, and read the number back
 * through libreclaw's own parser.
 */
static void
test_session_limits_reach_libreclaw(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-cfg-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "rendered.yaml", NULL);
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: busy\n"
        "    session:\n"
        "      max_wait_queue_depth: 7\n"
        "      max_queue_wait_seconds: 45\n"
        "      max_parked: 12\n", &error);
    g_autoptr(LcConfig) parsed = lc_config_new();
    GPtrArray *agents;
    g_autofree gchar *rendered = NULL;

    g_assert_no_error(error);
    g_assert_true(clawt_config_validate(config, &error));
    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);

    rendered = clawt_config_render_agent(
        config, g_ptr_array_index(agents, 0),
        "/tmp/s.sock", "/tmp/state", &error);
    g_assert_no_error(error);
    g_assert_nonnull(rendered);

    g_assert_true(g_file_set_contents(path, rendered, -1, &error));
    g_assert_no_error(error);
    g_assert_true(lc_config_load_from_path(parsed, path, &error));
    g_assert_no_error(error);

    g_assert_cmpint(lc_config_get_session_max_wait_queue_depth(parsed), ==, 7);
    g_assert_cmpint(lc_config_get_session_max_queue_wait_seconds(parsed), ==, 45);
    g_assert_cmpint(lc_config_get_session_max_parked(parsed), ==, 12);

    clawt_test_remove_tree(dir);
}

/* Unset, each default is stated rather than left to libreclaw. */
static void
test_session_limits_unset_render_the_default(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n  - id: plain\n", &error);
    GPtrArray *agents;
    g_autofree gchar *rendered = NULL;
    g_autofree gchar *after_max_sessions = NULL;
    guint i;

    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);

    rendered = clawt_config_render_agent(
        config, g_ptr_array_index(agents, 0),
        "/tmp/s.sock", "/tmp/state", NULL);

    for (i = 0; i < G_N_ELEMENTS(session_limit_keys); i++) {
        g_autofree gchar *line = g_strdup_printf("\n  %s: %d\n",
            session_limit_keys[i].key, session_limit_keys[i].fallback);

        g_assert_nonnull(strstr(rendered, line));
    }

    /* Placed right after max_sessions in the session block. */
    after_max_sessions = g_strdup(strstr(rendered, "\n  max_sessions: 10\n"));
    g_assert_nonnull(after_max_sessions);
    g_assert_true(g_str_has_prefix(
        after_max_sessions + strlen("\n  max_sessions: 10"),
        "\n  max_wait_queue_depth: 32\n"
        "  max_queue_wait_seconds: 300\n"
        "  max_parked: 0\n"));
}

/*
 * libreclaw reads each as a non-negative gint.  0 means something for all
 * three and is valid; a negative value or one past G_MAXINT is not.
 */
static void
test_session_limits_validate_rejects_impossible_counts(void)
{
    static const gchar *const bad[] = { "-1", "2147483648" };
    guint i;
    guint j;

    for (i = 0; i < G_N_ELEMENTS(session_limit_keys); i++) {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *yaml = g_strdup_printf(
            "agents:\n"
            "  - id: zero\n"
            "    session:\n"
            "      %s: 0\n", session_limit_keys[i].key);
        g_autoptr(ClawtConfig) config =
            clawt_config_load_from_string(yaml, &error);

        g_assert_no_error(error);
        g_assert_true(clawt_config_validate(config, &error));
        g_assert_no_error(error);

        for (j = 0; j < G_N_ELEMENTS(bad); j++) {
            g_autoptr(GError) bad_error = NULL;
            g_autoptr(GError) load_error = NULL;
            g_autofree gchar *bad_yaml = g_strdup_printf(
                "agents:\n"
                "  - id: impossible\n"
                "    session:\n"
                "      %s: %s\n", session_limit_keys[i].key, bad[j]);
            g_autoptr(ClawtConfig) bad_config =
                clawt_config_load_from_string(bad_yaml, &load_error);

            g_assert_no_error(load_error);
            g_assert_false(clawt_config_validate(bad_config, &bad_error));
            g_assert_error(bad_error, CLAWT_ERROR,
                           CLAWT_ERROR_CONFIG_INVALID);
            g_assert_nonnull(strstr(bad_error->message, "impossible"));
            g_assert_nonnull(strstr(bad_error->message,
                                    session_limit_keys[i].key));
        }
    }
}

/*
 * The render states 0 as 0, and replaces a negative value with the
 * default and a warning, as session.max_sessions does.
 */
static void
test_session_limits_render_replaces_impossible_counts(void)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS(session_limit_keys); i++) {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *yaml = g_strdup_printf(
            "agents:\n"
            "  - id: impossible\n"
            "    session:\n"
            "      %s: -1\n", session_limit_keys[i].key);
        g_autoptr(ClawtConfig) config =
            clawt_config_load_from_string(yaml, &error);
        g_autofree gchar *warning = g_strdup_printf(
            "*agent impossible: session.%s: -1*Using %d instead*",
            session_limit_keys[i].key, session_limit_keys[i].fallback);
        g_autofree gchar *line = g_strdup_printf("\n  %s: %d\n",
            session_limit_keys[i].key, session_limit_keys[i].fallback);
        GPtrArray *agents;
        g_autofree gchar *rendered = NULL;

        g_assert_no_error(error);
        agents = clawt_config_get_agents(config);

        g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING, warning);
        rendered = clawt_config_render_agent(
            config, g_ptr_array_index(agents, 0),
            "/tmp/s.sock", "/tmp/state", &error);
        g_test_assert_expected_messages();

        g_assert_no_error(error);
        g_assert_nonnull(rendered);
        g_assert_nonnull(strstr(rendered, line));
    }
}

/*
 * The routing mode reaches the agent's own config.yaml, and libreclaw
 * understands every value clawtilla can render.
 *
 * libreclaw has read session.routing_mode for as long as it has had a
 * router, and clawtilla had never written it -- so an agent's session
 * partitioning was unconfigurable from the fleet, and the chief of
 * staff this surfaced on was three context windows that had never met.
 * The schema's value list is lc_routing_mode_get_type() itself, so the
 * two ends cannot disagree about what exists; what can still break is
 * the *spelling* -- clawtilla renders enum nicknames and libreclaw's
 * parser historically accepted an underscore form -- so the walk below
 * renders every nickname and hands the result to libreclaw's own
 * parser.  A value that renders but does not parse is a mode a fleet
 * can name and silently not get: libreclaw warns and reverts to
 * sender_room, which is precisely the partitioning the operator was
 * trying to leave.
 */
static void
test_routing_mode_survives_the_render_parse_round_trip(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-cfg-XXXXXX", NULL);
    GEnumClass *cls = g_type_class_ref(LC_TYPE_ROUTING_MODE);
    guint i;

    /* Unset, the default is stated rather than omitted. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "agents:\n  - id: plain\n", &error);
        GPtrArray *agents;
        g_autofree gchar *rendered = NULL;

        g_assert_no_error(error);
        agents = clawt_config_get_agents(config);

        rendered = clawt_config_render_agent(
            config, g_ptr_array_index(agents, 0),
            "/tmp/s.sock", "/tmp/state", NULL);

        g_assert_nonnull(strstr(rendered,
                                "routing_mode: \"sender-room\""));
    }

    for (i = 0; i < cls->n_values; i++) {
        const GEnumValue *value = &cls->values[i];
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = NULL;
        g_autoptr(LcConfig) parsed = lc_config_new();
        GPtrArray *agents;
        g_autofree gchar *yaml = NULL;
        g_autofree gchar *rendered = NULL;
        g_autofree gchar *needle = NULL;
        g_autofree gchar *path = NULL;

        yaml = g_strdup_printf("agents:\n"
                               "  - id: modal\n"
                               "    session:\n"
                               "      routing_mode: %s\n",
                               value->value_nick);

        config = clawt_config_load_from_string(yaml, &error);
        g_assert_no_error(error);
        agents = clawt_config_get_agents(config);

        rendered = clawt_config_render_agent(
            config, g_ptr_array_index(agents, 0),
            "/tmp/s.sock", "/tmp/state", NULL);

        needle = g_strdup_printf("routing_mode: \"%s\"",
                                 value->value_nick);
        g_assert_nonnull(strstr(rendered, needle));

        /* And libreclaw's own parser reads the mode back out. */
        path = g_strdup_printf("%s/rendered-%s.yaml", dir,
                               value->value_nick);
        g_assert_true(g_file_set_contents(path, rendered, -1, &error));
        g_assert_no_error(error);

        g_assert_true(lc_config_load_from_path(parsed, path, &error));
        g_assert_no_error(error);

        g_assert_cmpint(lc_config_get_routing_mode(parsed), ==,
                        value->value);
    }

    g_type_class_unref(cls);
    clawt_test_remove_tree(dir);
}

/*
 * An orchestrator's routing defaults to agent mode.
 *
 * The role is the reason the mode exists: a chief of staff or a team
 * lead carries one operator's intent across conversations, and the
 * partitioned default is the wrong shape for that job.  The role moves
 * the *default* -- an explicit value always wins, in either direction,
 * and toggling the role writes nothing -- and the fleet-level spelling
 * of the chief role counts, because naming the chief in
 * orchestration.chief_of_staff is documented as equivalent to marking
 * the agent.
 */
static void
test_an_orchestrators_routing_defaults_to_agent(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "orchestration:\n"
        "  chief_of_staff: named\n"
        "agents:\n"
        "  - id: chief\n"
        "    chief_of_staff: true\n"
        "  - id: lead\n"
        "    team_role: lead\n"
        "  - id: worker\n"
        "  - id: contrarian\n"
        "    chief_of_staff: true\n"
        "    session:\n"
        "      routing_mode: sender-room\n"
        "  - id: named\n", &error);
    GPtrArray *agents;
    g_autofree gchar *rendered = NULL;

    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);
    g_assert_cmpuint(agents->len, ==, 5);

    g_assert_cmpstr(
        clawt_agent_config_get_string(g_ptr_array_index(agents, 0),
                                      "session.routing_mode"),
        ==, "agent");
    g_assert_cmpstr(
        clawt_agent_config_get_string(g_ptr_array_index(agents, 1),
                                      "session.routing_mode"),
        ==, "agent");
    g_assert_cmpstr(
        clawt_agent_config_get_string(g_ptr_array_index(agents, 2),
                                      "session.routing_mode"),
        ==, "sender-room");
    g_assert_cmpstr(
        clawt_agent_config_get_string(g_ptr_array_index(agents, 3),
                                      "session.routing_mode"),
        ==, "sender-room");
    g_assert_cmpstr(
        clawt_agent_config_get_string(g_ptr_array_index(agents, 4),
                                      "session.routing_mode"),
        ==, "agent");

    /* And the default reaches the rendered config.yaml, not only the
     * getter -- the render is what libreclaw actually reads. */
    rendered = clawt_config_render_agent(
        config, g_ptr_array_index(agents, 0),
        "/tmp/s.sock", "/tmp/state", NULL);
    g_assert_nonnull(strstr(rendered, "routing_mode: \"agent\""));
}

/*
 * An agent with a computer gets a standing per-turn directive naming it.
 *
 * An agent runs as a libreclaw process on the host, so its own bash,
 * read and write tools touch the host filesystem and its container is
 * reachable only through clawtilla_computer_exec. Nothing told it that,
 * and an agent with a perfectly good container sat in its workspace
 * running commands on the host and reporting, correctly, that it did
 * not appear to be in one.
 *
 * The suffix rather than the system prompt because a resumed session
 * never re-receives the system prompt: this is the rule that has to
 * hold on turn 200.
 */
static void
test_computer_directive_is_injected(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: boxed\n"
        "    computer: {type: container}\n"
        "  - id: guest\n"
        "    computer: {type: vm}\n"
        "  - id: talker\n"
        "    computer: {type: none}\n"
        "  - id: mine\n"
        "    computer: {type: container}\n"
        "    prompt_suffix: \"Always answer in French.\"\n",
        &error);
    GPtrArray *agents;
    g_autofree gchar *boxed = NULL;
    g_autofree gchar *guest = NULL;
    g_autofree gchar *talker = NULL;
    g_autofree gchar *mine = NULL;

    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);
    g_assert_cmpuint(agents->len, ==, 4);

    boxed = clawt_config_render_agent(config, g_ptr_array_index(agents, 0),
                                       "/tmp/s.sock", "/tmp/state", NULL);
    g_assert_nonnull(boxed);
    g_assert_nonnull(strstr(boxed, "prompt_suffix"));

    /* Named, so the agent can say which container it means. */
    g_assert_nonnull(strstr(boxed, "clawt-boxed"));
    g_assert_nonnull(strstr(boxed, "clawtilla_computer_exec"));

    guest = clawt_config_render_agent(config, g_ptr_array_index(agents, 1),
                                       "/tmp/s.sock", "/tmp/state", NULL);
    g_assert_nonnull(strstr(guest, "clawt-guest"));
    g_assert_nonnull(strstr(guest, "virtual machine"));

    /* Nothing to redirect for an agent with no computer. */
    talker = clawt_config_render_agent(config, g_ptr_array_index(agents, 2),
                                        "/tmp/s.sock", "/tmp/state", NULL);
    g_assert_null(strstr(talker, "prompt_suffix"));

    /*
     * The user's own suffix is kept alongside ours. Replacing it would
     * be a standing rule of theirs silently discarded.
     */
    mine = clawt_config_render_agent(config, g_ptr_array_index(agents, 3),
                                      "/tmp/s.sock", "/tmp/state", NULL);
    g_assert_nonnull(strstr(mine, "clawt-mine"));
    g_assert_nonnull(strstr(mine, "Always answer in French."));
}

/*
 * Mounts can be written, not only read.
 *
 * They are the only list an agent's configuration holds, and
 * clawt_agent_config_set_string() cannot express one -- it writes a
 * scalar at a dotted path. So the list was read and applied on every
 * start and no client could add to it: sharing a folder meant editing
 * the YAML by hand.
 */
static void
test_mounts_can_be_added_and_removed(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: boxed\n"
        "    computer: {type: container}\n",
        &error);
    ClawtAgentConfig *agent;
    g_autoptr(GPtrArray) before = NULL;
    g_autoptr(GPtrArray) after = NULL;
    g_autoptr(GPtrArray) gone = NULL;

    g_assert_no_error(error);
    agent = g_ptr_array_index(clawt_config_get_agents(config), 0);

    before = clawt_agent_config_get_mounts(agent);
    g_assert_cmpuint(before->len, ==, 0);

    {
        g_autoptr(ClawtMount) mount = clawt_mount_new("/srv/data", "/work");

        clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
        g_assert_true(clawt_agent_config_add_mount(agent, mount));
    }

    after = clawt_agent_config_get_mounts(agent);
    g_assert_cmpuint(after->len, ==, 1);
    g_assert_cmpstr(clawt_mount_get_target(g_ptr_array_index(after, 0)),
                    ==, "/work");
    g_assert_cmpint(clawt_mount_get_mode(g_ptr_array_index(after, 0)),
                    ==, CLAWT_MOUNT_MODE_RW);

    g_assert_false(clawt_agent_config_remove_mount(agent, "/nowhere"));
    g_assert_true(clawt_agent_config_remove_mount(agent, "/work"));

    gone = clawt_agent_config_get_mounts(agent);
    g_assert_cmpuint(gone->len, ==, 0);
}

/*
 * An agent that declares no mounts still gets the fleet's.
 *
 * Pinned from both spellings: no `mounts` key at all, and an explicit
 * empty list.  Removing an agent's only mount used to leave `mounts:
 * []` behind, and an empty list looks like an override -- somebody read
 * it as one, concluded the fleet default had been suppressed, and went
 * looking for a bug in the merge.  There is none: both spellings reach
 * mounts_from_node() as a zero-length list and the factory merges the
 * defaults either way.  This says so, so that stays true.
 */
static void
test_an_empty_mount_list_still_inherits_the_defaults(void)
{
    /*
     * A VM rather than a container, only because the container branch
     * of the factory refuses without podomation's module and `make
     * test` must not need one.  Both take mounts through the same
     * apply_mounts().
     */
    static const gchar *const yamls[] = {
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/srv/shared\"\n"
        "      target: \"/data/shared\"\n"
        "agents:\n"
        "  - id: boxed\n"
        "    computer: {type: vm}\n",

        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/srv/shared\"\n"
        "      target: \"/data/shared\"\n"
        "agents:\n"
        "  - id: boxed\n"
        "    computer:\n"
        "      type: vm\n"
        "      mounts: []\n"
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(yamls); i++) {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config =
            clawt_config_load_from_string(yamls[i], &error);
        g_autoptr(GPtrArray) defaults = NULL;
        g_autoptr(ClawtComputer) computer = NULL;
        GPtrArray *mounts;
        ClawtAgentConfig *agent;
        guint m;
        gboolean found = FALSE;

        g_assert_no_error(error);

        agent = clawt_config_get_agent(config, "boxed");
        g_assert_nonnull(agent);

        /* Its own list is empty under both spellings. */
        {
            g_autoptr(GPtrArray) own = clawt_agent_config_get_mounts(agent);

            g_assert_cmpuint(own->len, ==, 0);
        }

        defaults = clawt_config_get_default_mounts(config);
        g_assert_cmpuint(defaults->len, ==, 1);

        computer = clawt_computer_factory_create(agent, defaults, NULL,
                                                  &error);
        g_assert_no_error(error);

        mounts = clawt_computer_get_mounts(computer);

        for (m = 0; mounts != NULL && m < mounts->len; m++) {
            if (g_strcmp0(clawt_mount_get_target(
                              g_ptr_array_index(mounts, m)),
                          "/data/shared") == 0)
                found = TRUE;
        }

        g_assert_true(found);
    }
}

/*
 * A mount with no relabel is shared, not none.
 *
 * A schema default only applies to a scalar at a dotted path; nothing
 * applies one to a member of a list. So an entry written without
 * `relabel` came back as none -- and on an SELinux system an unlabelled
 * bind mount is visible inside the container with every access denied,
 * which reads like a permissions bug rather than a labelling one. Every
 * shared folder anyone declared failed.
 */
static void
test_a_mount_without_relabel_is_shared(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: boxed\n"
        "    computer:\n"
        "      type: container\n"
        "      mounts:\n"
        "        - source: /srv/a\n"
        "          target: /a\n"
        "        - source: /srv/b\n"
        "          target: /b\n"
        "          relabel: none\n",
        &error);
    g_autoptr(GPtrArray) mounts = NULL;

    g_assert_no_error(error);
    mounts = clawt_agent_config_get_mounts(
        g_ptr_array_index(clawt_config_get_agents(config), 0));

    g_assert_cmpuint(mounts->len, ==, 2);
    g_assert_cmpint(clawt_mount_get_relabel(g_ptr_array_index(mounts, 0)),
                    ==, CLAWT_RELABEL_SHARED);

    /* An explicit none is still none: this is a default, not a policy. */
    g_assert_cmpint(clawt_mount_get_relabel(g_ptr_array_index(mounts, 1)),
                    ==, CLAWT_RELABEL_NONE);
}


/* ── teams ───────────────────────────────────────────────────────── */

/*
 * Teams are optional, and a fleet that declares none must behave exactly
 * as it did before there were any -- which is the whole reason an empty
 * list is a normal answer rather than a missing section.
 */
static void
test_a_fleet_with_no_teams_has_none(void)
{
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string("agents:\n  - id: alpha\n", NULL);
    g_autoptr(GPtrArray) teams = clawt_config_get_teams(config);

    g_assert_nonnull(teams);
    g_assert_cmpuint(teams->len, ==, 0);
}

static void
test_teams_round_trip(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) teams = NULL;
    g_autoptr(ClawtTeamSpec) one = NULL;
    g_autoptr(GError) error = NULL;

    config = clawt_config_load_from_string("agents:\n  - id: alpha\n", NULL);

    g_assert_true(clawt_config_add_team(config, "research", &error));
    g_assert_no_error(error);

    g_assert_true(clawt_config_set_team_string(config, "research", "name",
                                               "Research"));
    g_assert_true(clawt_config_set_team_string(
        config, "research", "description",
        "Reads things and answers questions about them."));

    teams = clawt_config_get_teams(config);
    g_assert_cmpuint(teams->len, ==, 1);

    one = clawt_config_get_team(config, "research");
    g_assert_nonnull(one);
    g_assert_cmpstr(one->id, ==, "research");
    g_assert_cmpstr(one->name, ==, "Research");
    g_assert_nonnull(strstr(one->description, "answers questions"));
}

/*
 * A duplicate id is refused rather than added, because everything else
 * -- an agent's team, a delegation, the sidebar -- addresses a team by
 * that id, and two teams answering to one name is not a state anything
 * downstream can be right about.
 */
static void
test_a_duplicate_team_is_refused(void)
{
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string("agents:\n  - id: alpha\n", NULL);
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_config_add_team(config, "research", NULL));
    g_assert_false(clawt_config_add_team(config, "research", &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS);
}

/* ...and so is an id nothing could address it by. */
static void
test_a_team_id_must_be_usable(void)
{
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string("agents:\n  - id: alpha\n", NULL);
    g_autoptr(GError) error = NULL;

    g_assert_false(clawt_config_add_team(config, "Not A Team", &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
}

/*
 * The id is not settable through the field setter. Everything refers to
 * a team by it, so changing it in place would leave every agent naming a
 * team that no longer exists.
 */
static void
test_a_team_id_cannot_be_edited_in_place(void)
{
    g_autoptr(ClawtConfig) config =
        clawt_config_load_from_string("agents:\n  - id: alpha\n", NULL);

    g_assert_true(clawt_config_add_team(config, "research", NULL));
    g_assert_false(clawt_config_set_team_string(config, "research", "id",
                                                "other"));
}

/*
 * Removing a team leaves its agents alone. Being teamless is a state an
 * agent is allowed to be in, and rewriting every one of them from here
 * would be a second thing to get wrong.
 */
static void
test_removing_a_team_leaves_its_agents(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    ClawtAgentConfig *agent;

    config = clawt_config_load_from_string(
        "teams:\n  - id: research\n"
        "agents:\n  - id: alpha\n    team: research\n", NULL);

    g_assert_true(clawt_config_remove_team(config, "research"));
    g_assert_false(clawt_config_remove_team(config, "research"));

    agent = clawt_config_get_agent(config, "alpha");
    g_assert_nonnull(agent);
    g_assert_cmpstr(clawt_agent_config_get_string(agent, "team"), ==,
                    "research");
}

/*
 * Order decides the list, and ties keep the order the file has -- so a
 * fleet nobody has arranged does not reshuffle its own sidebar between
 * listings.
 */
static void
test_teams_come_back_in_order(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) teams = NULL;

    config = clawt_config_load_from_string(
        "teams:\n"
        "  - id: zulu\n"
        "  - id: alpha\n    order: -10\n"
        "  - id: mike\n", NULL);

    teams = clawt_config_get_teams(config);
    g_assert_cmpuint(teams->len, ==, 3);

    g_assert_cmpstr(((ClawtTeamSpec *)g_ptr_array_index(teams, 0))->id, ==,
                    "alpha");
    g_assert_cmpstr(((ClawtTeamSpec *)g_ptr_array_index(teams, 1))->id, ==,
                    "zulu");
    g_assert_cmpstr(((ClawtTeamSpec *)g_ptr_array_index(teams, 2))->id, ==,
                    "mike");
}

/*
 * Whether a schema key lives inside a list of mappings.
 *
 * The same derivation clawt-schema-render.c makes, and for the same
 * reason: an `agents.*` or `integrations.*` key belongs to a block and
 * is read by that block's own getter, not by the fleet one.  Derived
 * from CLAWT_SCHEMA_LIST_OF rather than from a list of section names,
 * so a seventh list added later is classified without editing this.
 */
static gboolean
key_is_inside_a_list_of(const gchar *key)
{
    const gchar *dot = key;

    while ((dot = strchr(dot, '.')) != NULL) {
        g_autofree gchar *prefix = g_strndup(key, (gsize)(dot - key));
        const ClawtSchemaEntry *parent = clawt_config_schema_lookup(prefix);

        if (parent != NULL && parent->type == CLAWT_SCHEMA_LIST_OF)
            return TRUE;

        dot++;
    }

    return FALSE;
}

/*
 * Every fleet-level list default is reachable through the fleet getter.
 *
 * clawt_config_get_string_list() was the one getter with no schema
 * fallback, so a STRING_LIST default was rendered into
 * data/default-config.yaml, written into docs/configuration-options.org
 * and handed to nobody.  The one key that has a default,
 * orchestration.repeat_thresholds, is read at every daemon start by
 * clawt_daemon_turn_configure(), which passed the NULL straight to
 * clawt_repeat_watch_set_thresholds() -- and that empties the array the
 * watch had filled with the same "5,10,20" in its own init.  Repeat
 * detection was therefore off on every fleet that had not written the
 * key out by hand, which is every fleet using the generated config,
 * since the key ships commented.
 *
 * Walked rather than named, and the expected value comes from the
 * schema, so this covers the next list default rather than this one.
 */
static void
test_every_fleet_list_default_is_reachable(void)
{
    g_autoptr(ClawtConfig) config = clawt_config_new();
    const ClawtSchemaEntry *entries;
    gsize n_entries = 0;
    gsize i;
    guint checked = 0;

    entries = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        g_auto(GStrv) got = NULL;
        g_auto(GStrv) want = NULL;
        guint n;

        if (entries[i].type != CLAWT_SCHEMA_STRING_LIST)
            continue;

        if (entries[i].default_value == NULL)
            continue;

        if (key_is_inside_a_list_of(entries[i].key))
            continue;

        got = clawt_config_get_string_list(config, entries[i].key);
        want = g_strsplit(entries[i].default_value, ",", -1);

        if (got == NULL)
            g_error("schema key '%s' declares the default '%s' and "
                    "clawt_config_get_string_list() answers NULL",
                    entries[i].key, entries[i].default_value);

        g_assert_cmpuint(g_strv_length(got), ==, g_strv_length(want));

        for (n = 0; want[n] != NULL; n++)
            g_assert_cmpstr(got[n], ==, want[n]);

        checked++;
    }

    /*
     * And the walk actually reached something.  A filter that excluded
     * every entry would leave this green with nothing tested, which is
     * the shape of failure this test exists to catch.
     */
    g_assert_cmpuint(checked, >, 0);
}

/*
 * A value written in the file still wins over the schema default.
 *
 * The fallback above is a fallback: a fleet that sets the key gets what
 * it asked for rather than the schema's answer laid over the top.
 */
static void
test_a_written_list_wins_over_the_schema_default(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_auto(GStrv) written = NULL;
    g_autoptr(GError) error = NULL;

    config = clawt_config_load_from_string(
        "orchestration:\n"
        "  repeat_thresholds: [7, 9]\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    written = clawt_config_get_string_list(config,
                                           "orchestration.repeat_thresholds");

    g_assert_nonnull(written);
    g_assert_cmpuint(g_strv_length(written), ==, 2);
    g_assert_cmpstr(written[0], ==, "7");
    g_assert_cmpstr(written[1], ==, "9");
}

/*
 * defaults.autostart reaches an agent that says nothing about it.
 *
 * The whole point of the `defaults:` section is that an agent which is
 * silent follows the fleet, and the schema says as much on
 * agents.runtime.autostart -- "Defaults to defaults.autostart."  There
 * was no relation behind that sentence, so the getter had nothing to
 * fall back through and answered FALSE for every agent however the
 * fleet was configured.  The daemon's autostart scheduling and the
 * `autostart` field in the agent listing both ask this getter, so a
 * fleet that asked for its agents to come up with the daemon got a
 * fleet that did not, and a client that showed the setting showed
 * `false` next to the `true` in the file.
 */
static void
test_defaults_autostart_reaches_a_silent_agent(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *silent;
    ClawtAgentConfig *explicit_off;

    config = clawt_config_load_from_string(
        "defaults:\n"
        "  autostart: true\n"
        "agents:\n"
        "  - id: follower\n"
        "  - id: refuser\n"
        "    runtime:\n"
        "      autostart: false\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    silent = clawt_config_get_agent(config, "follower");
    g_assert_nonnull(silent);
    g_assert_true(clawt_agent_config_get_boolean(silent,
                                                 "runtime.autostart"));

    /* And an agent that said so still overrides the fleet. */
    explicit_off = clawt_config_get_agent(config, "refuser");
    g_assert_nonnull(explicit_off);
    g_assert_false(clawt_agent_config_get_boolean(explicit_off,
                                                  "runtime.autostart"));
}

/*
 * A mount survives being written and read back, `create` and `required`
 * included.
 *
 * add_mount_to_node() wrote source, target, mode, type, relabel, size,
 * scope, agents and teams -- and not the two booleans, which
 * mounts_from_node() reads and clawt_daemon_mount_from_payload() takes
 * from the wire.  So `agent mount add --required=false --create` was
 * accepted, validated, reported as added and saved without them: the
 * next reload gave `required: true` and `create: false`, which are the
 * opposite of both.  For `required` that is the difference between a
 * laptop whose agent starts when a share is missing and one that
 * refuses to, which is exactly the case the option's own documentation
 * recommends it for.
 *
 * Round-tripped through the writer and the parser rather than asserting
 * on the YAML, so the test is about the two agreeing rather than about
 * a spelling.
 */
static void
test_a_mount_round_trips_every_field(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtConfig) reloaded = NULL;
    g_autoptr(ClawtMount) mount = NULL;
    g_autoptr(GPtrArray) written = NULL;
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    ClawtMount *back;

    config = clawt_config_load_from_string("agents:\n  - id: worker\n",
                                           &error);
    g_assert_no_error(error);

    agent = clawt_config_get_agent(config, "worker");
    g_assert_nonnull(agent);

    mount = clawt_mount_new("/srv/share", "/work/share");
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
    clawt_mount_set_create(mount, TRUE);
    clawt_mount_set_required(mount, FALSE);

    g_assert_true(clawt_agent_config_add_mount(agent, mount));

    yaml = clawt_config_to_string(config);
    g_assert_nonnull(yaml);

    reloaded = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);
    g_assert_nonnull(reloaded);

    written = clawt_agent_config_get_mounts(
        clawt_config_get_agent(reloaded, "worker"));

    g_assert_cmpuint(written->len, ==, 1);
    back = g_ptr_array_index(written, 0);

    g_assert_cmpstr(clawt_mount_get_target(back), ==, "/work/share");
    g_assert_cmpint(clawt_mount_get_mode(back), ==, CLAWT_MOUNT_MODE_RW);
    g_assert_true(clawt_mount_get_create(back));
    g_assert_false(clawt_mount_get_required(back));
}

/*
 * A mount that names no mode gets the mode the schema documents.
 *
 * The parser never consults a schema default for a mount -- the fields
 * come from clawt_mount_new() -- so the table's word and the code's
 * behaviour are two separate claims that nothing compared.  They had
 * come apart: `defaults.mounts.mode` said `rw` while every mount
 * without a mode was made read-only, which put "rw" into
 * data/example-config.yaml and docs/configuration-options.org as the
 * default for a list that reaches the whole fleet.  Wrong in the
 * unsafe direction, and the fix is the table rather than the parser:
 * a fleet-wide mount silently becoming writable is the failure the
 * agent-level row's own documentation is about.
 *
 * Both lists are checked from their own schema rows, so the two cannot
 * drift from the code or from each other unnoticed.
 */
static void
test_a_mount_without_a_mode_matches_the_schema(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) fleet = NULL;
    g_autoptr(GPtrArray) own = NULL;
    g_autoptr(GError) error = NULL;
    const ClawtSchemaEntry *entry;
    gint documented = 0;

    config = clawt_config_load_from_string(
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/tmp\"\n"
        "      target: \"/work/fleet\"\n"
        "agents:\n"
        "  - id: worker\n"
        "    computer:\n"
        "      mounts:\n"
        "        - source: \"/tmp\"\n"
        "          target: \"/work/own\"\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    entry = clawt_config_schema_lookup("defaults.mounts.mode");
    g_assert_nonnull(entry);
    g_assert_true(clawt_enum_from_nick(clawt_mount_mode_get_type(),
                                       entry->default_value, &documented));

    fleet = clawt_config_get_default_mounts(config);
    g_assert_cmpuint(fleet->len, ==, 1);
    g_assert_cmpint(clawt_mount_get_mode(g_ptr_array_index(fleet, 0)), ==,
                    documented);

    entry = clawt_config_schema_lookup("agents.computer.mounts.mode");
    g_assert_nonnull(entry);
    g_assert_true(clawt_enum_from_nick(clawt_mount_mode_get_type(),
                                       entry->default_value, &documented));

    own = clawt_agent_config_get_mounts(
        clawt_config_get_agent(config, "worker"));
    g_assert_cmpuint(own->len, ==, 1);
    g_assert_cmpint(clawt_mount_get_mode(g_ptr_array_index(own, 0)), ==,
                    documented);
}

/*
 * A misspelt agent value is read as what the agent would have had
 * without it -- the fleet's own `defaults:` value -- not the schema's
 * default for that key.  `computer.type: cotainer` under
 * `defaults.computer: container` came up with no computer (VENTURE #795).
 */
static void
test_a_misspelt_agent_enum_takes_the_fleet_value(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    config = clawt_config_load_from_string(
        "defaults:\n"
        "  computer: container\n"
        "agents:\n"
        "  - id: worker\n"
        "    computer:\n"
        "      type: cotainer\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);
    agent = clawt_config_get_agent(config, "worker");
    g_assert_nonnull(agent);

    g_assert_cmpint(clawt_agent_config_get_enum(agent, "computer.type"), ==,
                    CLAWT_COMPUTER_CONTAINER);
}

/*
 * A misspelt enum value falls back to the documented default, and says
 * so, rather than becoming zero.
 *
 * clawt_config_get_enum() returned 0 when the written nick did not
 * parse.  Zero is not "unset" for any of these types -- it is
 * `never` for a restart policy, `ro` for a mount mode, `none` for a
 * computer type -- so a typo silently selected a real, different,
 * documented behaviour.  `restart: sometimes` meant an agent that
 * would never be restarted, chosen by a fleet that had asked for the
 * opposite, with nothing in the log and nothing in `agent show` to
 * say which of the two had happened.
 *
 * The default is what the operator can look up, so that is what it
 * runs on, and the load-time walk that already reports unknown keys
 * reports the unknown value too.
 */
static void
test_a_misspelt_enum_falls_back_and_is_reported(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    const ClawtSchemaEntry *entry;
    GPtrArray *warnings;
    gint documented = 0;
    gboolean mentioned = FALSE;
    guint i;

    config = clawt_config_load_from_string(
        "defaults:\n"
        "  restart: sometimes\n"
        "agents:\n"
        "  - id: worker\n", &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    entry = clawt_config_schema_lookup("defaults.restart");
    g_assert_nonnull(entry);
    g_assert_true(clawt_enum_from_nick(entry->enum_type(),
                                       entry->default_value, &documented));

    g_assert_cmpint(clawt_config_get_enum(config, "defaults.restart"), ==,
                    documented);

    /*
     * And it is not a silent substitution: a value nobody can look up
     * has to be reported the way an unknown key is.
     */
    warnings = clawt_config_get_warnings(config);
    g_assert_nonnull(warnings);

    for (i = 0; i < warnings->len; i++) {
        const gchar *said = g_ptr_array_index(warnings, i);

        if (strstr(said, "sometimes") != NULL &&
            strstr(said, "defaults.restart") != NULL)
            mentioned = TRUE;
    }

    g_assert_true(mentioned);
}

/*
 * grok.attention_days and grok.retention_days: the schema's defaults
 * (3 and 30, since 0.52.0) are what an unset config reads, a value set
 * survives the write-and-read round trip, and unsetting goes back to the
 * default.  Regressing it documents one window and runs another.
 */
static void
test_the_grok_windows_round_trip(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtConfig) reread = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    const ClawtSchemaEntry *attention =
        clawt_config_schema_lookup("grok.attention_days");
    const ClawtSchemaEntry *retention =
        clawt_config_schema_lookup("grok.retention_days");

    g_assert_nonnull(attention);
    g_assert_nonnull(retention);
    g_assert_cmpstr(attention->default_value, ==, "3");
    g_assert_cmpstr(retention->default_value, ==, "30");
    g_assert_cmpstr(attention->since, ==, "0.52.0");
    g_assert_cmpstr(retention->since, ==, "0.52.0");

    config = clawt_config_load_from_string("agents:\n  - id: worker\n",
                                           &error);
    g_assert_no_error(error);
    g_assert_cmpint(clawt_config_get_int(config, "grok.attention_days"), ==, 3);
    g_assert_cmpint(clawt_config_get_int(config, "grok.retention_days"), ==,
                    30);

    g_assert_true(clawt_config_set_int(config, "grok.attention_days", 0));
    g_assert_true(clawt_config_set_int(config, "grok.retention_days", 90));

    text = clawt_config_to_string(config);
    reread = clawt_config_load_from_string(text, &error);
    g_assert_no_error(error);
    g_assert_cmpint(clawt_config_get_int(reread, "grok.attention_days"), ==,
                    0);
    g_assert_cmpint(clawt_config_get_int(reread, "grok.retention_days"), ==,
                    90);

    g_assert_true(clawt_config_unset(reread, "grok.retention_days"));
    g_assert_cmpint(clawt_config_get_int(reread, "grok.retention_days"), ==,
                    30);
}

/*
 * notices.keep and notices.keep_days: the schema's defaults (500 and 30,
 * since 0.52.0) are what an unset config reads, a value set survives the
 * write-and-read round trip, and unsetting goes back to the default.
 * Regressing it documents one retention and prunes to another.
 */
static void
test_the_notice_retention_round_trips(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtConfig) reread = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    const ClawtSchemaEntry *keep =
        clawt_config_schema_lookup("notices.keep");
    const ClawtSchemaEntry *days =
        clawt_config_schema_lookup("notices.keep_days");

    g_assert_nonnull(keep);
    g_assert_nonnull(days);
    g_assert_cmpstr(keep->default_value, ==, "500");
    g_assert_cmpstr(days->default_value, ==, "30");
    g_assert_cmpstr(keep->since, ==, "0.52.0");
    g_assert_cmpstr(days->since, ==, "0.52.0");
    g_assert_cmpint(atoi(keep->default_value), ==,
                    CLAWT_NOTICES_KEEP_DEFAULT);
    g_assert_cmpint(atoi(days->default_value), ==,
                    CLAWT_NOTICES_KEEP_DAYS_DEFAULT);

    config = clawt_config_load_from_string("agents:\n  - id: worker\n",
                                           &error);
    g_assert_no_error(error);
    g_assert_cmpint(clawt_config_get_int(config, "notices.keep"), ==, 500);
    g_assert_cmpint(clawt_config_get_int(config, "notices.keep_days"), ==,
                    30);

    g_assert_true(clawt_config_set_int(config, "notices.keep", 50));
    g_assert_true(clawt_config_set_int(config, "notices.keep_days", 0));

    text = clawt_config_to_string(config);
    reread = clawt_config_load_from_string(text, &error);
    g_assert_no_error(error);
    g_assert_cmpint(clawt_config_get_int(reread, "notices.keep"), ==, 50);
    g_assert_cmpint(clawt_config_get_int(reread, "notices.keep_days"), ==,
                    0);

    g_assert_true(clawt_config_unset(reread, "notices.keep"));
    g_assert_cmpint(clawt_config_get_int(reread, "notices.keep"), ==, 500);
}

/* ── computer.container.selinux_level ────────────────────────────── */

/* One container agent with @level, as a whole config. */
static ClawtConfig *
selinux_config(const gchar *level)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = g_strdup_printf(
        "agents:\n"
        "  - id: alpha\n"
        "    computer:\n"
        "      type: container\n"
        "      container:\n"
        "        selinux_level: \"%s\"\n", level);
    ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

    g_assert_no_error(error);
    return config;
}

/*
 * The key at load: auto, random and a level leave the agent usable; any
 * other value disables just that agent with the reason, and validation
 * -- somebody asking whether the file is right -- calls it an error.
 */
static void
test_selinux_level_at_load(void)
{
    static const gchar *const good[] = {
        "auto", "random", "s0:c100,c200", "s0:c5", NULL
    };
    static const gchar *const bad[] = {
        "s0:c200,c100", "s0:c1024", "s0:c01", "s0:c1,c2,c3", "teams", NULL
    };
    guint i;

    for (i = 0; good[i] != NULL; i++) {
        g_autoptr(ClawtConfig) config = selinux_config(good[i]);
        g_autoptr(GError) error = NULL;
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "alpha");

        g_assert_false(clawt_agent_config_is_shadow(agent));
        g_assert_true(clawt_config_validate(config, &error));
        g_assert_no_error(error);
    }

    for (i = 0; bad[i] != NULL; i++) {
        g_autoptr(ClawtConfig) config = selinux_config(bad[i]);
        g_autoptr(GError) error = NULL;
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "alpha");

        g_assert_true(clawt_agent_config_is_shadow(agent));
        g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                                "selinux_level"));
        g_assert_false(clawt_config_validate(config, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
        g_assert_nonnull(strstr(error->message, "agent alpha"));
    }

    /* disable is refused by name, and says what it would have done. */
    {
        g_autoptr(ClawtConfig) config = selinux_config("disable");
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "alpha");

        g_assert_true(clawt_agent_config_is_shadow(agent));
        g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                                "confinement off"));
    }

    /* Unset is the documented default. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "agents:\n  - id: alpha\n", &error);

        g_assert_no_error(error);
        g_assert_cmpstr(clawt_agent_config_get_string(
                            clawt_config_get_agent(config, "alpha"),
                            CLAWT_SELINUX_LEVEL_KEY), ==, "auto");
    }

    /* A shared machine's entry is checked even with nobody on it. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "computers:\n"
            "  - id: build\n"
            "    type: container\n"
            "    container:\n"
            "      selinux_level: label=disable\n", &error);

        g_assert_no_error(error);
        g_assert_false(clawt_config_validate(config, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
        g_assert_nonnull(strstr(error->message, "computer build"));
    }
}

/* ── computer.container.init ────────────────────────────────────── */

/* One container agent with init: @value (unquoted YAML), as a whole config. */
static ClawtConfig *
init_config(const gchar *value)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = g_strdup_printf(
        "agents:\n"
        "  - id: alpha\n"
        "    computer:\n"
        "      type: container\n"
        "      container:\n"
        "        init: %s\n", value);
    ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

    g_assert_no_error(error);
    return config;
}

/*
 * On unless turned off; any spelling of a boolean is read; anything else
 * disables that agent with the reason, and validation calls it an error,
 * rather than the lenient boolean reading it as false -- which would
 * recreate a kept container for a typo.  A shared machine's entry is
 * checked too, and its value reaches the agents on it.
 */
static void
test_container_init_key(void)
{
    static const gchar *const on[] = { "true", "yes", "on", "1", NULL };
    static const gchar *const off[] = { "false", "no", "off", "0", NULL };
    static const gchar *const bad[] = { "ture", "maybe", "\"2\"", NULL };
    guint i;

    /* Unset is the documented default: on. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "agents:\n  - id: alpha\n", &error);

        g_assert_no_error(error);
        g_assert_true(clawt_agent_config_get_boolean(
            clawt_config_get_agent(config, "alpha"), CLAWT_CONTAINER_INIT_KEY));
    }

    for (i = 0; on[i] != NULL; i++) {
        g_autoptr(ClawtConfig) config = init_config(on[i]);
        g_autoptr(GError) error = NULL;
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "alpha");

        g_assert_false(clawt_agent_config_is_shadow(agent));
        g_assert_true(clawt_agent_config_get_boolean(agent, CLAWT_CONTAINER_INIT_KEY));
        g_assert_true(clawt_config_validate(config, &error));
        g_assert_no_error(error);
    }

    for (i = 0; off[i] != NULL; i++) {
        g_autoptr(ClawtConfig) config = init_config(off[i]);
        g_autoptr(GError) error = NULL;
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "alpha");

        g_assert_false(clawt_agent_config_is_shadow(agent));
        g_assert_false(clawt_agent_config_get_boolean(agent, CLAWT_CONTAINER_INIT_KEY));
        g_assert_true(clawt_config_validate(config, &error));
        g_assert_no_error(error);
    }

    for (i = 0; bad[i] != NULL; i++) {
        g_autoptr(ClawtConfig) config = init_config(bad[i]);
        g_autoptr(GError) error = NULL;
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "alpha");

        g_assert_true(clawt_agent_config_is_shadow(agent));
        g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                                CLAWT_CONTAINER_INIT_KEY));
        g_assert_false(clawt_config_validate(config, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
        g_assert_nonnull(strstr(error->message, "agent alpha"));
    }

    /* A shared machine's entry is checked even with nobody on it. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "computers:\n"
            "  - id: build\n"
            "    type: container\n"
            "    container:\n"
            "      init: maybe\n", &error);

        g_assert_no_error(error);
        g_assert_false(clawt_config_validate(config, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
        g_assert_nonnull(strstr(error->message, "computer build"));
        g_assert_nonnull(strstr(error->message, "container.init"));
    }

    /* And an agent on a shared machine reads the machine's value. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
            "computers:\n"
            "  - id: build\n"
            "    type: container\n"
            "    container:\n"
            "      init: false\n"
            "agents:\n"
            "  - id: alpha\n"
            "    computer:\n"
            "      use: build\n", &error);

        g_assert_no_error(error);
        g_assert_false(clawt_agent_config_get_boolean(
            clawt_config_get_agent(config, "alpha"), CLAWT_CONTAINER_INIT_KEY));
    }
}

/* The SELinux warnings among @config's, in order. */
static GPtrArray *
selinux_warnings_of(ClawtConfig *config)
{
    GPtrArray *all = clawt_config_get_warnings(config);
    GPtrArray *out = g_ptr_array_new();
    guint i;

    for (i = 0; all != NULL && i < all->len; i++) {
        const gchar *text = g_ptr_array_index(all, i);

        if (g_str_has_prefix(text, "SELinux labelling:"))
            g_ptr_array_add(out, (gpointer)text);
    }

    return out;
}

/* A config, loaded, with no error. */
static ClawtConfig *
config_from(const gchar *yaml)
{
    g_autoptr(GError) error = NULL;
    ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

    g_assert_no_error(error);
    return config;
}

/*
 * Two containers on one writable folder at different levels is the
 * trap: a warning naming the folder and both agents, at load (which is
 * what `config validate` prints) and through the function the Fleet page
 * reads.  A warning, not an error: the file is still valid.
 */
static void
test_selinux_shared_folder_warns(void)
{
    g_autoptr(ClawtConfig) config = config_from(
        "agents:\n"
        "  - id: alpha\n"
        "    team: red\n"
        "    computer:\n"
        "      type: container\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-src\n"
        "          target: /data/source\n"
        "          required: false\n"
        "          mode: rw\n"
        "  - id: beta\n"
        "    team: blue\n"
        "    computer:\n"
        "      type: container\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-src\n"
        "          target: /work\n"
        "          required: false\n"
        "          mode: rw\n");
    g_autoptr(GPtrArray) warnings = selinux_warnings_of(config);
    g_autoptr(GError) error = NULL;
    const gchar *text;

    g_assert_cmpuint(warnings->len, ==, 1);
    text = g_ptr_array_index(warnings, 0);
    g_assert_nonnull(strstr(text, "/tmp/clawt-selinux-src"));
    g_assert_nonnull(strstr(text, "alpha at team red's level"));
    g_assert_nonnull(strstr(text, "beta at team blue's level"));
    g_assert_nonnull(strstr(text, "labelling problem"));

    g_assert_true(clawt_config_validate(config, &error));
    g_assert_no_error(error);

    /*
     * With the stored pairs the comparison is of pairs: a team and an
     * explicit level that are the same pair do not warn.
     */
    {
        g_autoptr(ClawtConfig) same = config_from(
            "agents:\n"
            "  - id: alpha\n"
            "    team: red\n"
            "    computer:\n"
            "      type: container\n"
            "      mounts:\n"
            "        - source: /tmp/clawt-selinux-src\n"
            "          target: /data/source\n"
            "          required: false\n"
            "          mode: rw\n"
            "  - id: beta\n"
            "    computer:\n"
            "      type: container\n"
            "      container:\n"
            "        selinux_level: s0:c1,c2\n"
            "      mounts:\n"
            "        - source: /tmp/clawt-selinux-src\n"
            "          target: /data/source\n"
            "          required: false\n"
            "          mode: rw\n");
        g_autoptr(GHashTable) stored = g_hash_table_new(g_str_hash,
                                                        g_str_equal);
        g_auto(GStrv) by_name = NULL;
        g_auto(GStrv) by_pair = NULL;

        g_hash_table_insert(stored, (gpointer)"red", (gpointer)"s0:c1,c2");

        by_name = clawt_selinux_level_shared_mount_warnings(same, NULL);
        g_assert_nonnull(by_name);
        g_assert_nonnull(strstr(by_name[0], "beta at s0:c1,c2"));

        by_pair = clawt_selinux_level_shared_mount_warnings(same, stored);
        g_assert_null(by_pair);
    }
}

/*
 * The cases that must stay quiet: one team under auto (one level), both
 * read-only (nobody writes anything to be unreadable), a shared machine
 * (one container), and agents with only clawtilla's own workspace and
 * exchange -- which this warning leaves to the documentation.
 */
static void
test_selinux_shared_folder_quiet(void)
{
    static const gchar *const yamls[] = {
        /* one team, auto */
        "agents:\n"
        "  - id: alpha\n"
        "    team: forge\n"
        "    computer:\n"
        "      type: container\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-src\n"
        "          target: /data/source\n"
        "          required: false\n"
        "          mode: rw\n"
        "  - id: beta\n"
        "    team: forge\n"
        "    computer:\n"
        "      type: container\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-src\n"
        "          target: /data/source\n"
        "          required: false\n"
        "          mode: rw\n",

        /* both read-only, at random pairs */
        "agents:\n"
        "  - id: alpha\n"
        "    computer:\n"
        "      type: container\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-src\n"
        "          target: /data/source\n"
        "          required: false\n"
        "          mode: ro\n"
        "  - id: beta\n"
        "    computer:\n"
        "      type: container\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-src\n"
        "          target: /data/source\n"
        "          required: false\n"
        "          mode: ro\n",

        /* one shared machine: one container, whatever its level */
        "computers:\n"
        "  - id: build\n"
        "    type: container\n"
        "    mounts:\n"
        "      - source: /tmp/clawt-selinux-src\n"
        "        target: /data/source\n"
        "        required: false\n"
        "        mode: rw\n"
        "agents:\n"
        "  - id: alpha\n"
        "    computer:\n"
        "      use: build\n"
        "  - id: beta\n"
        "    computer:\n"
        "      use: build\n",

        /* only the built-in workspace and exchange: never compared */
        "defaults:\n"
        "  exchange_dir: /tmp/clawt-selinux-exchange\n"
        "agents:\n"
        "  - id: alpha\n"
        "    computer:\n"
        "      type: container\n"
        "      container:\n"
        "        selinux_level: random\n"
        "  - id: beta\n"
        "    computer:\n"
        "      type: container\n"
        "      container:\n"
        "        selinux_level: random\n",

        /* a host agent writing the same folder is not a container */
        "agents:\n"
        "  - id: alpha\n"
        "    computer:\n"
        "      type: container\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-src\n"
        "          target: /data/source\n"
        "          required: false\n"
        "          mode: rw\n"
        "  - id: beta\n"
        "    computer:\n"
        "      type: none\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-src\n"
        "          target: /data/source\n"
        "          required: false\n"
        "          mode: rw\n",
        NULL
    };
    guint i;

    for (i = 0; yamls[i] != NULL; i++) {
        g_autoptr(ClawtConfig) config = config_from(yamls[i]);
        g_autoptr(GPtrArray) warnings = selinux_warnings_of(config);

        if (warnings->len != 0)
            g_test_message("case %u warned: %s", i,
                           (const gchar *)g_ptr_array_index(warnings, 0));
        g_assert_cmpuint(warnings->len, ==, 0);
    }
}

/*
 * Random against random warns -- podman's two random pairs are never
 * the same -- and so do nested sources and a reader at another level
 * than the writer: ~/source rw in one container and ~/source/project ro
 * in another is still a folder the reader cannot read.  A fleet-wide
 * shared folder reaches both without either naming it.
 */
static void
test_selinux_shared_folder_nested_and_random(void)
{
    g_autoptr(ClawtConfig) config = config_from(
        "defaults:\n"
        "  mounts:\n"
        "    - source: /tmp/clawt-selinux-src\n"
        "      target: /data/source\n"
        "      required: false\n"
        "      mode: rw\n"
        "agents:\n"
        "  - id: alpha\n"
        "    computer:\n"
        "      type: container\n"
        "  - id: beta\n"
        "    computer:\n"
        "      type: container\n"
        "      default_mounts: false\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-src/project\n"
        "          target: /work\n"
        "          required: false\n"
        "          mode: ro\n"
        "  - id: gamma\n"
        "    computer:\n"
        "      type: container\n"
        "      default_mounts: false\n"
        "      mounts:\n"
        "        - source: /tmp/clawt-selinux-srcother\n"
        "          target: /work\n"
        "          required: false\n"
        "          mode: rw\n");
    g_autoptr(GPtrArray) warnings = selinux_warnings_of(config);
    const gchar *text;

    g_assert_cmpuint(warnings->len, ==, 1);
    text = g_ptr_array_index(warnings, 0);

    /* Named by the outer folder, with both agents at the random pair. */
    g_assert_nonnull(strstr(text, "/tmp/clawt-selinux-src is"));
    g_assert_nonnull(strstr(text, "alpha at podman's random pair"));
    g_assert_nonnull(strstr(text, "beta at podman's random pair"));

    /* A sibling sharing only a prefix of the name is not inside it. */
    g_assert_null(strstr(text, "gamma"));
}

static void
test_the_cost_tags(void)
{
    static const gchar *const known[] = { "fix", "verification", NULL };
    static const gchar *const unknown[] = { "fix", "fixes", NULL };
    g_autoptr(ClawtConfig) defaults = config_from("agents: []\n");
    g_autoptr(ClawtConfig) ruled = config_from(
        "cost:\n"
        "  tags: [fix, review, chat]\n"
        "  tag_rules:\n"
        "    - origin: \"trigger:forge-pr-*\"\n"
        "      tags: [review]\n"
        "    - origin: operator\n"
        "      tags: [chat]\n");
    g_autoptr(ClawtConfig) bad_rule = config_from(
        "cost:\n"
        "  tag_rules:\n"
        "    - origin: \"routine:*\"\n"
        "      tags: [chores]\n");
    g_autoptr(ClawtConfig) bad_name = config_from(
        "cost:\n  tags: [fix, \"a+b\"]\n");
    g_autoptr(ClawtConfig) reserved = config_from(
        "cost:\n  tags: [fix, untagged]\n");
    g_autoptr(GPtrArray) rules = clawt_config_get_cost_tag_rules(ruled);
    g_autoptr(GError) error = NULL;
    ClawtCostTagRule *first;

    g_assert_true(clawt_config_check_cost_tags(defaults, known, &error));
    g_assert_no_error(error);
    g_assert_true(clawt_config_check_cost_tags(defaults, NULL, &error));

    g_assert_false(clawt_config_check_cost_tags(defaults, unknown, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_assert_cmpstr(error->message, ==,
                    "unknown tag 'fixes'; cost.tags has: feature, fix, "
                    "verification, review, ops, research, chat, routine");
    g_clear_error(&error);

    g_assert_cmpuint(rules->len, ==, 2);
    first = g_ptr_array_index(rules, 0);
    g_assert_cmpstr(first->origin, ==, "trigger:forge-pr-*");
    g_assert_cmpstr(first->tags[0], ==, "review");
    g_assert_true(clawt_config_validate(ruled, &error));
    g_assert_no_error(error);

    g_assert_false(clawt_config_validate(bad_rule, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
    g_assert_nonnull(strstr(error->message, "cost.tag_rules[0]"));
    g_assert_nonnull(strstr(error->message, "'chores'"));
    g_clear_error(&error);

    g_assert_false(clawt_config_validate(bad_name, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
    g_clear_error(&error);
    g_assert_false(clawt_config_validate(reserved, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
}

/*
 * VENTURE #435: an agent configuration outlives the configuration that
 * made it.  A reload frees the old ClawtConfig while every ClawtAgent
 * still holds its agent configuration, and a request served from a loop
 * iteration nested in that reload read the freed tree -- SIGSEGV in
 * node_at_path().  Held past the config, it reads its own values still,
 * and fleet-wide ones as the schema's defaults.  Run under ASan.
 */
static void
test_an_agent_config_outlives_its_config(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtAgentConfig) agent = NULL;
    g_autofree gchar *workspace = NULL;
    ClawtConfig *config;

    config = clawt_config_load_from_string(
        "defaults:\n"
        "  workspace_root: /srv/fleet\n"
        "computers:\n"
        "  - id: build\n"
        "    type: container\n"
        "agents:\n"
        "  - id: kudu\n"
        "    name: Kudu\n"
        "    computer:\n"
        "      use: build\n", &error);
    g_assert_no_error(error);

    agent = clawt_agent_config_ref(clawt_config_get_agent(config, "kudu"));
    g_assert_cmpint(clawt_agent_config_get_enum(agent, "computer.type"), ==,
                    CLAWT_COMPUTER_CONTAINER);

    g_object_unref(config);

    g_assert_cmpstr(clawt_agent_config_get_string(agent, "name"), ==,
                    "Kudu");
    g_assert_null(clawt_agent_config_get_config(agent));
    /* The shared machine went with its config: the agent's own node. */
    (void)clawt_agent_config_get_enum(agent, "computer.type");
    workspace = clawt_agent_config_get_workspace(agent);
    g_assert_nonnull(workspace);
    g_assert_true(g_str_has_suffix(workspace, "/kudu"));
}

/*
 * agent rename (0.92.0): every value the schema marks as naming an agent
 * follows the agent, in every shape it is written in -- a scalar at the
 * top, a list inside list entries, a value inside another agent's block
 * -- and nothing that merely looks like it (another agent's id, a
 * keyword) does.  Walked from the schema's own flag, so this test is
 * also the check that the walk reaches each shape.
 */
static void
test_renaming_an_agent_follows_every_reference(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    g_autofree gchar *text = NULL;
    guint references = 0;

    config = clawt_config_load_from_string(
        "orchestration:\n"
        "  chief_of_staff: kudu\n"
        "defaults:\n"
        "  mounts:\n"
        "    - source: /srv/shared\n"
        "      scope: selected\n"
        "      agents: [kudu, oryx]\n"
        "rooms:\n"
        "  - id: standup\n"
        "    members: [oryx, kudu]\n"
        "routines:\n"
        "  - id: morning\n"
        "    agent: kudu\n"
        "    instructions: hi\n"
        "    schedule: manual\n"
        "    when:\n"
        "      all:\n"
        "        - on: computer\n"
        "          agent: kudu\n"
        "        - any:\n"
        "            - on: computer\n"
        "              agent: oryx\n"
        "triggers:\n"
        "  - id: hook\n"
        "    agent: oryx\n"
        "    agents: [kudu]\n"
        "    room: dm:kudu:user\n"
        "    instructions: go\n"
        "integrations:\n"
        "  - name: mail\n"
        "    type: email\n"
        "    per_agent:\n"
        "      kudu:\n"
        "        username: antelope\n"
        "      oryx:\n"
        "        username: gemsbok\n"
        "federation:\n"
        "  rules:\n"
        "    - 'tier:trusted: agents=*,!kudu; delegate=ask'\n"
        "agents:\n"
        "  - id: kudu\n"
        "    name: Kudu\n"
        "  - id: oryx\n"
        "    review_by: kudu\n"
        "    memories:\n"
        "      readers: eland, kudu\n"
        "  - id: eland\n"
        "    review_by: lead\n", &error);
    g_assert_no_error(error);

    g_assert_true(clawt_config_rename_agent(config, "kudu", "impala",
                                            &references, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(references, ==, 11);

    g_assert_null(clawt_config_get_agent(config, "kudu"));
    g_assert_nonnull(clawt_config_get_agent(config, "impala"));
    g_assert_cmpstr(clawt_agent_config_get_string(
                        clawt_config_get_agent(config, "impala"), "name"),
                    ==, "Kudu");
    g_assert_cmpstr(clawt_config_get_string(config,
                                            "orchestration.chief_of_staff"),
                    ==, "impala");
    g_assert_cmpstr(clawt_agent_config_get_string(
                        clawt_config_get_agent(config, "oryx"), "review_by"),
                    ==, "impala");
    g_assert_cmpstr(clawt_agent_config_get_string(
                        clawt_config_get_agent(config, "eland"), "review_by"),
                    ==, "lead");

    g_assert_cmpstr(clawt_agent_config_get_string(
                        clawt_config_get_agent(config, "oryx"),
                        "memories.readers"),
                    ==, "eland, impala");

    /* The entry's own id and the eleven references, and no "kudu" left. */
    text = clawt_config_to_string(config);
    g_assert_null(strstr(text, "kudu"));
    {
        g_auto(GStrv) pieces = g_strsplit(text, "impala", -1);

        /* the direct room's halves are sorted again around it */
        g_assert_cmpuint(g_strv_length(pieces) - 1, ==, 12);
    }
    g_assert_nonnull(strstr(text, "dm:impala:user"));
    g_assert_nonnull(strstr(text, "agents=*,!impala; delegate=ask"));
    {
        g_autofree gchar *per_agent = NULL;
        const gchar *block = strstr(text, "per_agent:");

        g_assert_nonnull(block);
        per_agent = g_strndup(block, 200);
        g_assert_nonnull(strstr(per_agent, "impala:"));
        g_assert_nonnull(strstr(per_agent, "antelope"));
        g_assert_nonnull(strstr(per_agent, "gemsbok"));
    }

    /* Refusals change nothing. */
    g_assert_false(clawt_config_rename_agent(config, "impala", "oryx", NULL,
                                             &error));
    g_assert_true(g_error_matches(error, CLAWT_ERROR,
                                  CLAWT_ERROR_ALREADY_EXISTS));
    g_clear_error(&error);
    /* a sender name the routing keys on, and a room's id */
    g_assert_false(clawt_config_rename_agent(config, "impala", "user", NULL,
                                             &error));
    g_assert_true(g_error_matches(error, CLAWT_ERROR,
                                  CLAWT_ERROR_INVALID_ARGUMENT));
    g_clear_error(&error);
    g_assert_false(clawt_config_rename_agent(config, "impala", "standup",
                                             NULL, &error));
    g_assert_true(g_error_matches(error, CLAWT_ERROR,
                                  CLAWT_ERROR_ALREADY_EXISTS));
    g_clear_error(&error);
    g_assert_false(clawt_config_rename_agent(config, "impala", "no good",
                                             NULL, &error));
    g_assert_true(g_error_matches(error, CLAWT_ERROR,
                                  CLAWT_ERROR_INVALID_ARGUMENT));
    g_clear_error(&error);
    g_assert_false(clawt_config_rename_agent(config, "ghost", "spirit", NULL,
                                             &error));
    g_assert_true(g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND));
    g_assert_nonnull(clawt_config_get_agent(config, "impala"));
}

/*
 * VENTURE #453: the first write after `--generate-config` dropped every
 * commented-out option -- 2262 comment lines became 1376 -- because the
 * YAML library attached a comment block to nothing once a blank line
 * separated it from the key below.  Fixed in yaml-glib; this is the end
 * to end check that a write keeps them, in place: the same comment lines
 * in the same order, and each commented option still under its section.
 */
static GPtrArray *
comment_lines(const gchar *text)
{
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
    guint i;

    for (i = 0; lines[i] != NULL; i++) {
        const gchar *p = lines[i];

        while (*p == ' ' || *p == '\t')
            p++;

        if (*p == '#')
            g_ptr_array_add(out, g_strdup(lines[i]));
    }

    return out;
}

static void
test_a_write_keeps_the_starter_configs_comments(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-config-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    g_autofree gchar *generated = clawt_config_schema_render_default();
    g_autofree gchar *written = NULL;
    g_autoptr(GPtrArray) before = NULL;
    g_autoptr(GPtrArray) after = NULL;
    g_autoptr(GError) error = NULL;
    ClawtConfig *config;
    guint i;

    g_assert_true(g_file_set_contents(path, generated, -1, NULL));

    config = clawt_config_load(path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(clawt_config_add_agent(config, "alpha", &error));
    g_assert_no_error(error);
    g_assert_true(clawt_config_save(config, &error));
    g_assert_no_error(error);
    clawt_config_wait_for_saves(config);
    g_object_unref(config);

    g_assert_true(g_file_get_contents(path, &written, NULL, NULL));
    before = comment_lines(generated);
    after = comment_lines(written);

    g_assert_cmpuint(before->len, >, 1000);
    g_assert_cmpuint(after->len, ==, before->len);

    /* Same lines, same order, same indentation. */
    for (i = 0; i < before->len; i++)
        g_assert_cmpstr(g_ptr_array_index(after, i), ==,
                        g_ptr_array_index(before, i));

    clawt_test_remove_tree(dir);
}

/*
 * An empty string in clawtilla.yaml means "not set", in both quotings.
 * yaml-glib used to parse a quoted "" as null, so an agent's
 * `model: ""` or `model: ''` always fell back to the fleet's
 * defaults.model; since it reads them as the empty string, the config
 * reader has to say so itself or every such key stops its fallback and
 * the agent is rendered with an empty model.
 */
static void
test_an_empty_string_is_unset(void)
{
    static const gchar *text =
        "defaults:\n"
        "  model: opus\n"
        "agents:\n"
        "  - id: dq\n"
        "    model:\n"
        "      model: \"\"\n"
        "  - id: sq\n"
        "    model:\n"
        "      model: ''\n";
    g_autoptr(GError) error = NULL;
    ClawtConfig *config = clawt_config_load_from_string(text, &error);

    g_assert_no_error(error);
    g_assert_cmpstr(clawt_agent_config_get_string(
                        clawt_config_get_agent(config, "dq"), "model.model"),
                    ==, "opus");
    g_assert_cmpstr(clawt_agent_config_get_string(
                        clawt_config_get_agent(config, "sq"), "model.model"),
                    ==, "opus");
    g_object_unref(config);
}

/* Adds an item called `new-one` to the list section @section. */
static gboolean
add_to_section(ClawtConfig *config, const gchar *section, GError **error)
{
    if (g_str_equal(section, "agents"))
        return clawt_config_add_agent(config, "new-one", error) != NULL;
    if (g_str_equal(section, "teams"))
        return clawt_config_add_team(config, "new-one", error);
    if (g_str_equal(section, "projects"))
        return clawt_config_add_project(config, "new-one", error);
    if (g_str_equal(section, "routines"))
        return clawt_config_add_routine(config, "new-one", error) != NULL;
    if (g_str_equal(section, "triggers"))
        return clawt_config_add_trigger(config, "new-one", error) != NULL;
    if (g_str_equal(section, "integrations"))
        return clawt_config_add_integration(config, "new-one", "matrix", error) != NULL;
    if (g_str_equal(section, "rooms"))
        return clawt_config_add_room(config, "new-one", "New", NULL, error);
    return clawt_config_add_account(config, "new-one", "claude-code", "/nowhere/claude",
                                    NULL, error);
}

/*
 * A list section with everything in it commented out is an empty list:
 * the first item added goes in it, and the comments stay (#1020).  One
 * written as something else is refused, and is left as it was.
 */
static void
test_adding_to_a_bare_section_keeps_its_comments(void)
{
    static const gchar *const sections[] = {
        "agents", "teams", "projects", "routines", "triggers", "integrations", "rooms",
        "accounts"
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(sections); i++) {
        g_autofree gchar *bare = g_strdup_printf(
            "# above it\n%s:  # beside it\n  # - id: commented-out\n", sections[i]);
        g_autofree gchar *wrong = g_strdup_printf("%s:\n  mine: kept\n", sections[i]);
        g_autofree gchar *text = NULL;
        g_autofree gchar *after = NULL;
        g_autoptr(ClawtConfig) config = NULL;
        g_autoptr(ClawtConfig) other = NULL;
        g_autoptr(GError) error = NULL;

        g_test_message("%s", sections[i]);
        config = clawt_config_load_from_string(bare, &error);
        g_assert_no_error(error);
        g_assert_true(add_to_section(config, sections[i], &error));
        g_assert_no_error(error);
        text = clawt_config_to_string(config);
        g_assert_nonnull(strstr(text, "new-one"));
        g_assert_nonnull(strstr(text, "# above it"));
        g_assert_nonnull(strstr(text, "# beside it"));
        g_assert_nonnull(strstr(text, "# - id: commented-out"));

        other = clawt_config_load_from_string(wrong, NULL);
        if (other == NULL)
            continue;
        g_assert_false(add_to_section(other, sections[i], &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
        after = clawt_config_to_string(other);
        g_assert_nonnull(strstr(after, "mine: kept"));
    }
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/config/container-init", test_container_init_key);
    g_test_add_func("/config/save/a-late-save-keeps-its-actor",
                    test_a_save_landing_late_keeps_its_actor);
    g_test_add_func("/config/save/lands-on-the-next-iteration",
                    test_a_save_lands_on_the_next_iteration);
    g_test_add_func("/config/save/a-replacement-text-holds-off-saves",
                    test_a_replacement_text_is_written_and_holds_off_saves);
    g_test_add_func("/config/save-text/would-not-load",
                    test_a_text_that_would_not_load_is_refused);
    g_test_add_func("/config/save/linked-config-stays-linked",
                    test_a_linked_config_stays_linked);
    g_test_add_func("/config/empty-section-takes-a-value",
                    test_an_empty_section_takes_a_value);
    g_test_add_func("/config/selinux-level/at-load",
                    test_selinux_level_at_load);
    g_test_add_func("/config/selinux-level/shared-folder-warns",
                    test_selinux_shared_folder_warns);
    g_test_add_func("/config/selinux-level/shared-folder-quiet",
                    test_selinux_shared_folder_quiet);
    g_test_add_func("/config/selinux-level/shared-folder-nested-and-random",
                    test_selinux_shared_folder_nested_and_random);

    g_test_add_func("/config/reads-configured", test_reads_configured_values);
    g_test_add_func("/config/calls-warn", test_calls_warn);
    g_test_add_func("/config/agent-enum-typo-warns",
                    test_agent_enum_typo_warns);
    g_test_add_func("/config/teams/none-by-default",
                    test_a_fleet_with_no_teams_has_none);
    g_test_add_func("/config/teams/round-trip", test_teams_round_trip);
    g_test_add_func("/config/teams/duplicate-refused",
                    test_a_duplicate_team_is_refused);
    g_test_add_func("/config/teams/id-must-be-usable",
                    test_a_team_id_must_be_usable);
    g_test_add_func("/config/teams/id-not-editable",
                    test_a_team_id_cannot_be_edited_in_place);
    g_test_add_func("/config/teams/remove-leaves-agents",
                    test_removing_a_team_leaves_its_agents);
    g_test_add_func("/config/teams/ordered", test_teams_come_back_in_order);
    g_test_add_func("/config/mounts-writable",
                    test_mounts_can_be_added_and_removed);
    g_test_add_func("/config/mounts/empty-list-still-inherits",
                    test_an_empty_mount_list_still_inherits_the_defaults);
    g_test_add_func("/config/mount-relabel-default",
                    test_a_mount_without_relabel_is_shared);
    g_test_add_func("/config/computer-directive",
                    test_computer_directive_is_injected);
    g_test_add_func("/config/schema-defaults", test_falls_back_to_schema_defaults);
    g_test_add_func("/config/agent-inherits-defaults",
                    test_agent_inherits_from_defaults);
    g_test_add_func("/config/save-preserves-comments",
                    test_save_preserves_comments);
    g_test_add_func("/config/save-idempotent", test_save_is_idempotent);
    g_test_add_func("/config/set-round-trip", test_set_and_reload_round_trip);
    g_test_add_func("/config/written-value-documented",
                    test_written_value_gets_schema_comment);
    g_test_add_func("/config/unset-returns-default",
                    test_unset_returns_to_default);
    g_test_add_func("/config/unknown-key-warns", test_unknown_key_warns_but_loads);
    g_test_add_func("/config/unknown-agent-key-warns",
                    test_unknown_agent_key_warns);
    g_test_add_func("/config/face/unknown-warns", test_unknown_face_warns);
    g_test_add_func("/config/face/schema-lists-shapes",
                    test_face_schema_lists_every_shape);
    g_test_add_func("/config/malformed-yaml", test_malformed_yaml_is_an_error);
    g_test_add_func("/config/empty-is-valid", test_empty_config_is_valid);
    g_test_add_func("/config/comment-only-valid",
                    test_comment_only_config_is_valid);

    g_test_add_func("/config/agents/list", test_agent_list_and_lookup);
    g_test_add_func("/config/agents/add-remove", test_add_and_remove_agent);
    g_test_add_func("/config/agents/scratch", test_scratch_agent);
    g_test_add_func("/config/scratch-agent-container",
                    test_a_scratch_agent_has_its_own_container);
    g_test_add_func("/config/agents/duplicate-id",
                    test_duplicate_agent_id_is_refused);
    g_test_add_func("/config/agents/invalid-ids",
                    test_invalid_agent_ids_are_refused);
    g_test_add_func("/config/agents/reserved-sender-names",
                    test_reserved_sender_names_are_not_agent_ids);
    g_test_add_func("/config/agents/unknown-computer-shadow",
                    test_unknown_computer_type_becomes_shadow);
    g_test_add_func("/config/agents/unknown-tools-listing-shadow",
                    test_unknown_tools_listing_becomes_shadow);
    g_test_add_func("/config/agents/two-chiefs",
                    test_two_chiefs_of_staff_is_a_shadow);
    g_test_add_func("/config/agents/host-needs-confirmation",
                    test_host_computer_needs_confirmation);
    g_test_add_func("/config/agents/unconfined-host-needs-the-fleet",
                    test_unconfined_host_needs_the_fleet_to_agree);
    g_test_add_func("/config/agents/unknown-computer-type-names-every-type",
                    test_unknown_computer_type_names_every_type);
    g_test_add_func("/config/unimplemented-option-says-so",
                    test_an_unimplemented_option_says_so);
    g_test_add_func("/config/implemented-jitter-is-quiet",
                    test_an_implemented_jitter_is_quiet);
    g_test_add_func("/config/implemented-room-limit-is-quiet",
                    test_an_implemented_room_limit_is_quiet);
    g_test_add_func("/config/comma-separated-member-list-is-refused",
                    test_a_comma_separated_member_list_is_refused);
    g_test_add_func("/config/yaml-list-of-members-is-three-members",
                    test_a_yaml_list_of_members_is_three_members);
    g_test_add_func("/config/lone-member-scalar-is-still-a-member",
                    test_a_lone_member_scalar_is_still_a_member);
    g_test_add_func("/config/malformed-member-gets-the-id-rule",
                    test_a_malformed_member_gets_the_id_rule);
    g_test_add_func("/config/ordinary-config-is-quiet",
                    test_an_ordinary_config_is_quiet);
    g_test_add_func("/config/scalar-written-as-a-list-warns",
                    test_a_scalar_written_as_a_list_warns);
    g_test_add_func("/config/agents/mounts", test_mounts_are_parsed);
    g_test_add_func("/config/agents/mount-round-trips-every-field",
                    test_a_mount_round_trips_every_field);
    g_test_add_func("/config/agents/mount-without-a-mode-matches-the-schema",
                    test_a_mount_without_a_mode_matches_the_schema);
    g_test_add_func("/config/agents/overlapping-mounts",
                    test_overlapping_mount_targets_are_a_shadow);
    g_test_add_func("/config/agents/workspace-default",
                    test_agent_workspace_defaults_under_root);

    g_test_add_func("/config/list-defaults/every-fleet-list-default-is-reachable",
                    test_every_fleet_list_default_is_reachable);
    g_test_add_func("/config/list-defaults/a-written-list-wins",
                    test_a_written_list_wins_over_the_schema_default);
    g_test_add_func("/config/defaults/autostart-reaches-a-silent-agent",
                    test_defaults_autostart_reaches_a_silent_agent);
    g_test_add_func("/config/enums/a-misspelt-agent-value-takes-the-fleet-value",
                    test_a_misspelt_agent_enum_takes_the_fleet_value);
    g_test_add_func("/config/enums/a-misspelt-value-falls-back-and-is-reported",
                    test_a_misspelt_enum_falls_back_and_is_reported);

    g_test_add_func("/config/file/save-atomic",
                    test_save_writes_atomically_and_keeps_a_backup);
    g_test_add_func("/config/file/missing-loads-defaults",
                    test_missing_file_loads_as_defaults);
    g_test_add_func("/config/validate-rejects", test_validate_rejects_impossible_values);
    g_test_add_func(
        "/config/session-timeout-minutes/unset-renders-the-default",
        test_session_timeout_minutes_unset_renders_the_default);
    g_test_add_func("/config/render/no-libreclaw-skills-dir",
                    test_no_libreclaw_skills_directory_is_rendered);
    g_test_add_func(
        "/config/session-timeout-minutes/never-expire-renders",
        test_session_timeout_minutes_never_expire_renders);
    g_test_add_func(
        "/config/session-timeout-minutes/positive-value-renders",
        test_session_timeout_minutes_positive_value_renders);
    g_test_add_func(
        "/config/session-timeout-minutes/validate-rejects-zero-and-below-negative-one",
        test_session_timeout_minutes_validate_rejects_zero_and_below_negative_one);
    g_test_add_func(
        "/config/session-timeout-minutes/render-replaces-zero-and-below-negative-one",
        test_session_timeout_minutes_render_replaces_zero_and_below_negative_one);
    g_test_add_func(
        "/config/session-max-sessions/reaches-libreclaw",
        test_session_max_sessions_reaches_libreclaw);
    g_test_add_func(
        "/config/session-max-sessions/unset-renders-the-default",
        test_session_max_sessions_unset_renders_the_default);
    g_test_add_func(
        "/config/session-max-sessions/validate-rejects-impossible-counts",
        test_session_max_sessions_validate_rejects_impossible_counts);
    g_test_add_func(
        "/config/session-max-sessions/render-replaces-impossible-counts",
        test_session_max_sessions_render_replaces_impossible_counts);
    g_test_add_func(
        "/config/session-limits/reach-libreclaw",
        test_session_limits_reach_libreclaw);
    g_test_add_func(
        "/config/session-limits/unset-render-the-default",
        test_session_limits_unset_render_the_default);
    g_test_add_func(
        "/config/session-limits/validate-rejects-impossible-counts",
        test_session_limits_validate_rejects_impossible_counts);
    g_test_add_func(
        "/config/session-limits/render-replaces-impossible-counts",
        test_session_limits_render_replaces_impossible_counts);
    g_test_add_func("/config/agent-change/rollback-restores-the-block",
                    test_agent_change_rollback_restores_the_block);
    g_test_add_func("/config/agent-change/commit-keeps-it",
                    test_agent_change_commit_keeps_it);
    g_test_add_func("/config/agent-change/without-begin-is-nothing",
                    test_agent_change_without_begin_is_nothing);
    g_test_add_func("/config/agent-change/begin-again-starts-over",
                    test_agent_change_begin_again_starts_over);
    g_test_add_func("/config/agent-change/rollback-leaves-other-agents",
                    test_agent_change_rollback_leaves_other_agents);
    g_test_add_func(
        "/config/routing-mode-survives-the-render-parse-round-trip",
        test_routing_mode_survives_the_render_parse_round_trip);
    g_test_add_func(
        "/config/an-orchestrators-routing-defaults-to-agent",
        test_an_orchestrators_routing_defaults_to_agent);
    g_test_add_func("/config/grok-windows-round-trip",
                    test_the_grok_windows_round_trip);
    g_test_add_func("/config/notice-retention-round-trip",
                    test_the_notice_retention_round_trips);
    g_test_add_func("/config/cost-tags", test_the_cost_tags);
    g_test_add_func("/config/an-empty-string-is-unset",
                    test_an_empty_string_is_unset);
    g_test_add_func("/config/a-write-keeps-the-starter-configs-comments",
                    test_a_write_keeps_the_starter_configs_comments);
    g_test_add_func("/config/adding-to-a-bare-section-keeps-its-comments",
                    test_adding_to_a_bare_section_keeps_its_comments);
    g_test_add_func("/config/rename-agent-follows-every-reference",
                    test_renaming_an_agent_follows_every_reference);
    g_test_add_func("/config/agent-config-outlives-its-config",
                    test_an_agent_config_outlives_its_config);
    g_test_add_func("/config/checkout-identity-and-trailers",
                    test_checkout_identity_and_trailers);

    return g_test_run();
}
