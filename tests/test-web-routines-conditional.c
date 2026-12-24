/*
 * test-web-routines-conditional.c - The web conditional routine builder
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Hermetic: no daemon, no browser.  The builder's source is included, as
 * test-web-schedule includes the Schedule page, and so is the CLI's
 * routine.c, so that the form and `clawtilla routine add` can be asked
 * for the same routine and the two objects compared.
 *
 * Every assertion is on HTML a browser would receive, or on the object
 * the daemon would receive.  Nothing here needs a script: the add-row,
 * add-group and remove controls are submit buttons that post the form
 * back, and the test posts it back the way a browser without JavaScript
 * would.
 */

#include "clawtilla.h"

#include <glib.h>
#include <string.h>

#include "clawt-test-util.h"

#include "../clients/web/web-app.c"
#include "../clients/web/web-files.c"
#include "../clients/web/web-guard.c"
#include "../clients/web/web-ui.c"
#include "../clients/web/web-style.c"
#include "../clients/web/web-routine-builder.c"
#include "../clients/cli/routine.c"

/* The frame needs the fleet and the topbar; nothing here draws one. */
HtmxElement *
clawt_web_sidebar(ClawtWebApp *app, const gchar *selected, ClawtPage view,
                  const ClawtWebLook *look)
{
	(void)app;
	(void)selected;
	(void)view;
	(void)look;
	return HTMX_ELEMENT(htmx_div_new());
}

HtmxElement *
clawt_web_topbar(ClawtWebApp *app, const gchar *agent_id, ClawtPage view)
{
	(void)app;
	(void)agent_id;
	(void)view;
	return HTMX_ELEMENT(htmx_div_new());
}

/* -- A posted form ---------------------------------------------------- */

static GHashTable *
form_new(void)
{
	return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

static void
put(GHashTable *form, const gchar *name, const gchar *value)
{
	g_hash_table_insert(form, g_strdup(name), g_strdup(value));
}

static const gchar *
table_lookup(gpointer data, const gchar *name)
{
	return g_hash_table_lookup(data, name);
}

/* The routine-level fields every form here posts. */
static void
put_routine(GHashTable *form)
{
	put(form, "id", "gate");
	put(form, "agent", "researcher");
	put(form, "mode", "builder");
	put(form, "every", "10m");
	put(form, "fire", "while_true");
	put(form, "cooldown", "1h");
	put(form, "max_runs_per_day", "3");
	put(form, "once", "true");
	put(form, "once__present", "1");
	put(form, "expires", "2026-12-01");
	put(form, "instructions", "Look");
	put(form, "weekday", "monday");
}

/* A leaf at @prefix: its type, kind and one field. */
static void
put_leaf(GHashTable *form, const gchar *prefix, const gchar *kind,
         const gchar *field, const gchar *value)
{
	g_autofree gchar *name = g_strdup_printf("%s.t", prefix);

	put(form, name, "leaf");
	g_free(name);
	name = g_strdup_printf("%s.k", prefix);
	put(form, name, kind);
	g_free(name);
	name = g_strdup_printf("%s.f.%s", prefix, field);
	put(form, name, value);
}

static void
put_group(GHashTable *form, const gchar *prefix, const gchar *type)
{
	g_autofree gchar *name = g_strdup_printf("%s.t", prefix);

	put(form, name, type);
}

static gchar *
render(HtmxElement *element)
{
	g_autoptr(HtmxElement) owned = element;

	return htmx_element_render(owned);
}

static JsonNode *
parse(const gchar *text)
{
	g_autoptr(GError) error = NULL;
	JsonNode *node = json_from_string(text, &error);

	g_assert_no_error(error);
	g_assert_nonnull(node);

	return node;
}

/* -- Form -> tree -> the CLI's JSON ----------------------------------- */

/*
 * all of: a command, and not(any of: a file that exists, a time window).
 * The same routine as one `routine add` line.
 */
static void
test_the_form_makes_the_same_json_as_the_cli(void)
{
	g_autoptr(GHashTable) form = form_new();
	g_autoptr(RbState) state = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) mine = NULL;
	g_autoptr(JsonNode) theirs = NULL;
	const gchar *method = NULL;
	gchar *argv[] = {
		"clawtilla", "routine", "add", "gate",
		"--agent", "researcher",
		"--conditional",
		"--every", "10m",
		"--when",
		"{\"all\":["
		"{\"kind\":\"command\",\"command\":\"git status\",\"timeout\":5,"
		"\"for\":2},"
		"{\"not\":{\"any\":["
		"{\"kind\":\"file\",\"path\":\"run/ready\",\"exists\":true},"
		"{\"kind\":\"time_window\",\"days\":\"weekdays\",\"start\":\"09:00\","
		"\"end\":\"17:00\",\"timezone\":\"America/Detroit\"}"
		"]}}]}",
		"--instructions", "Look",
		"--fire", "while_true",
		"--cooldown", "1h",
		"--max-runs-per-day", "3",
		"--once",
		"--expires", "2026-12-01",
		NULL
	};
	gint status;

	put_routine(form);
	put_group(form, "w", "all");
	put_leaf(form, "w.0", "command", "command", "git status");
	put(form, "w.0.f.timeout", "5");
	put(form, "w.0.for", "2");
	put_group(form, "w.1", "any");
	put(form, "w.1.nots", "1");
	put(form, "w.1.not", "true");
	put(form, "w.1.not__present", "1");
	put_leaf(form, "w.1.0", "file", "path", "run/ready");
	put(form, "w.1.0.f.exists", "true");
	put_leaf(form, "w.1.1", "time_window", "days", "weekdays");
	put(form, "w.1.1.f.start", "09:00");
	put(form, "w.1.1.f.end", "17:00");
	put(form, "w.1.1.f.timezone", "America/Detroit");

	state = rb_state_from_lookup(table_lookup, form);
	mine = rb_payload(state, &error);
	g_assert_no_error(error);
	g_assert_nonnull(mine);

	status = clawt_cli_routine_change_payload(
		(gint)G_N_ELEMENTS(argv) - 1, argv, &theirs, &method, &error);
	g_assert_cmpint(status, ==, CLAWT_CLI_ROUTINE_OK);
	g_assert_no_error(error);
	g_assert_cmpstr(method, ==, "routine.add");

	/* The web form says what the CLI says, member for member. */
	if (!json_node_equal(mine, theirs)) {
		g_autofree gchar *a = json_to_string(mine, TRUE);
		g_autofree gchar *b = json_to_string(theirs, TRUE);

		g_test_message("web: %s\ncli: %s", a, b);
		g_test_fail();
	}

	/* And a field that is not a whole number is refused with its path. */
	put(form, "w.0.f.timeout", "soon");
	g_clear_pointer(&state, rb_state_free);
	state = rb_state_from_lookup(table_lookup, form);
	g_clear_pointer(&mine, json_node_unref);
	g_clear_error(&error);
	mine = rb_payload(state, &error);
	g_assert_null(mine);
	g_assert_nonnull(error);
	g_assert_true(g_str_has_prefix(error->message,
	                               "when.all[0].timeout: "));
}

/* -- The no-JavaScript round trip ------------------------------------- */

static gboolean
has(const gchar *html, const gchar *needle)
{
	return strstr(html, needle) != NULL;
}

static void
test_add_and_remove_rows_round_trip_without_script(void)
{
	g_autoptr(GHashTable) form = form_new();
	g_autoptr(RbState) state = NULL;
	g_autofree gchar *html = NULL;
	g_autofree gchar *again = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	JsonObject *when;
	JsonArray *all;

	put_routine(form);
	put_group(form, "w", "all");
	put_leaf(form, "w.0", "command", "command", "echo first");

	/* A browser posts the form with the pressed button's value. */
	state = rb_state_from_lookup(table_lookup, form);
	g_assert_true(rb_edit(state->root, "add_leaf:w"));
	g_assert_cmpuint(state->root->children->len, ==, 2);
	html = render(rb_render_view(state, "researcher"));

	/* The form is plain: it posts, and no script is in the page's way. */
	g_assert_true(has(html, "method=\"post\""));
	g_assert_true(has(html, "action=\"/routines/conditional/build\""));
	g_assert_true(has(html, "name=\"action\" value=\"add_leaf:w\"")
	              || has(html, "value=\"add_leaf:w\""));
	g_assert_true(has(html, "type=\"submit\""));

	/* The old row kept what was typed, and the new one is there. */
	g_assert_true(has(html, "value=\"echo first\""));
	g_assert_true(has(html, "name=\"w.1.t\""));
	g_assert_true(has(html, "name=\"w.1.k\""));
	g_assert_true(has(html, "name=\"w.1.f.command\""));

	/* Fill in the new row, add a nested group, and post it all back. */
	g_hash_table_remove_all(form);
	put_routine(form);
	put_group(form, "w", "all");
	put_leaf(form, "w.0", "command", "command", "echo first");
	put_leaf(form, "w.1", "command", "command", "echo second");
	put_group(form, "w.2", "any");
	put_leaf(form, "w.2.0", "mailbox", "agent", "researcher");
	put(form, "w.2.0.f.depth", "4");

	g_clear_pointer(&state, rb_state_free);
	state = rb_state_from_lookup(table_lookup, form);
	g_assert_cmpuint(state->root->children->len, ==, 3);
	g_assert_true(rb_edit(state->root, "add_leaf:w.2"));
	again = render(rb_render_view(state, "researcher"));
	g_assert_true(has(again, "name=\"w.2.1.k\""));
	g_assert_true(has(again, "value=\"remove:w.2.1\""));
	g_assert_true(has(again, "value=\"remove:w.1\""));

	/* Take the first row out: the rest move up and are numbered again. */
	g_clear_pointer(&state, rb_state_free);
	state = rb_state_from_lookup(table_lookup, form);
	g_assert_true(rb_edit(state->root, "remove:w.0"));
	g_free(again);
	again = render(rb_render_view(state, "researcher"));
	g_assert_false(has(again, "value=\"echo first\""));
	g_assert_true(has(again, "value=\"echo second\""));
	g_assert_false(has(again, "name=\"w.3.t\""));
	g_assert_true(has(again, "name=\"w.1.0.f.depth\""));

	/* The root cannot be removed, and a path that is not there is nothing. */
	g_assert_true(rb_edit(state->root, "remove:w"));
	g_assert_true(rb_edit(state->root, "remove:w.9"));
	g_assert_cmpuint(state->root->children->len, ==, 2);
	g_assert_false(rb_edit(state->root, "refresh"));

	/* What is left saves as the tree the page showed. */
	payload = rb_payload(state, &error);
	g_assert_no_error(error);
	when = json_object_get_object_member(json_node_get_object(payload),
	                                     "when");
	all = json_object_get_array_member(when, "all");
	g_assert_cmpuint(json_array_get_length(all), ==, 2);
	g_assert_cmpstr(
		json_object_get_string_member(
			json_array_get_object_element(all, 0), "command"),
		==, "echo second");
}

/* -- YAML ------------------------------------------------------------- */

static void
test_the_yaml_view_round_trips_through_the_engine(void)
{
	g_autoptr(GHashTable) form = form_new();
	g_autoptr(RbState) state = NULL;
	g_autoptr(RbState) back = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) second = NULL;
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(GHashTable) yaml_form = form_new();
	g_autofree gchar *yaml = NULL;

	put_routine(form);
	put_group(form, "w", "any");
	put_leaf(form, "w.0", "url", "url", "https://example.org/health");
	put(form, "w.0.f.status", "200");
	put_leaf(form, "w.1", "command", "command", "true");

	state = rb_state_from_lookup(table_lookup, form);
	first = rb_tree_normal(state->root, &error);
	g_assert_no_error(error);
	tree = clawt_condition_parse_json(first, "when", &error);
	g_assert_no_error(error);
	yaml = clawt_condition_to_yaml(tree, &error);
	g_assert_no_error(error);

	/* Post the YAML box back, as the builder's "Edit as YAML" shows it. */
	put_routine(yaml_form);
	put(yaml_form, "mode", "yaml");
	put(yaml_form, "yaml", yaml);
	back = rb_state_from_lookup(table_lookup, yaml_form);
	g_assert_null(back->error);
	g_assert_nonnull(back->root);
	second = rb_tree_normal(back->root, &error);
	g_assert_no_error(error);
	g_assert_true(json_node_equal(first, second));

	/* A field the kind does not have is refused, with its path. */
	put(yaml_form, "yaml", "kind: command\ncommand: ls\nbogus: 1\n");
	g_clear_pointer(&back, rb_state_free);
	back = rb_state_from_lookup(table_lookup, yaml_form);
	g_assert_nonnull(back->root);
	g_clear_error(&error);
	g_assert_null(rb_payload(back, &error));
	g_assert_nonnull(error);
	g_assert_true(has(error->message, "when"));
	g_assert_true(has(error->message, "bogus"));

	/* A box that is not YAML says so, keeps what was typed, saves nothing. */
	put(yaml_form, "yaml", "kind: [command\n  command: : :\n");
	g_clear_pointer(&back, rb_state_free);
	back = rb_state_from_lookup(table_lookup, yaml_form);
	g_assert_null(back->root);
	g_assert_nonnull(back->error);
	g_assert_cmpstr(back->yaml, ==, "kind: [command\n  command: : :\n");
	g_clear_error(&error);
	g_assert_null(rb_payload(back, &error));
	g_assert_nonnull(error);
}

/* -- Untrusted text --------------------------------------------------- */

/*
 * The page with every quoted attribute value emptied.  A value inside
 * quotes can hold `<` and `>` and be inert, which is why attributes are
 * escaped for the quote and the ampersand only; what must never appear is
 * markup outside them, or a quote that ends the value early.
 */
static gchar *
markup_only(const gchar *html)
{
	g_autoptr(GRegex) regex = g_regex_new("=\"[^\"]*\"", 0, 0, NULL);

	g_assert_nonnull(regex);

	return g_regex_replace_literal(regex, html, -1, 0, "=\"\"", 0, NULL);
}

static void
test_hostile_text_is_escaped_everywhere_it_is_drawn(void)
{
	static const gchar *const COMMAND =
		"\"><script>alert(1)</script><img src=x onerror=alert(2)>";
	static const gchar *const CODE =
		"</textarea><script>alert(3)</script>";
	g_autoptr(GHashTable) form = form_new();
	g_autoptr(RbState) state = NULL;
	g_autofree gchar *html = NULL;
	g_autofree gchar *table = NULL;
	g_autofree gchar *history = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(JsonNode) hist = NULL;
	gchar *bare = NULL;

	put_routine(form);
	put_group(form, "w", "all");
	put_leaf(form, "w.0", "command", "command", COMMAND);
	put(form, "w.0.f.stdout_matches", "(?:<b>x</b>)\"'&");
	put_leaf(form, "w.1", "crispy", "code", CODE);
	put(form, "w.1.f.path", "a\"b");
	put(form, "instructions", "</textarea><script>alert(4)</script>");
	put(form, "description", "\"><svg onload=alert(5)>");

	state = rb_state_from_lookup(table_lookup, form);
	html = render(rb_render_view(state, "researcher"));

	bare = markup_only(html);
	g_assert_false(has(bare, "<script"));
	g_assert_false(has(bare, "<img"));
	g_assert_false(has(bare, "<svg"));
	g_assert_false(has(bare, "<b>x"));
	g_assert_false(has(bare, "</textarea><script"));
	/* A quote in a value is the entity, so it cannot end the value, and
	 * since htmx-glib 1.0.1 an angle bracket is one too. */
	g_assert_true(has(html, "value=\"&quot;&gt;&lt;script&gt;alert(1)"));
	g_assert_false(has(html, "value=\"\"><script"));
	g_assert_true(has(html, "a&quot;b"));
	/* Text content is escaped, and still shown. */
	g_assert_true(has(html, "&lt;/textarea&gt;&lt;script&gt;alert(3)")
	              || has(html, "&lt;/textarea>&lt;script>alert(3)"));

	/* The same in the YAML box. */
	state->yaml_mode = TRUE;
	g_clear_pointer(&state->yaml, g_free);
	state->yaml = g_strdup("kind: command\ncommand: \"</textarea>"
	                       "<script>alert(6)</script>\"\n");
	g_free(html);
	html = render(rb_render_view(state, "researcher"));
	g_free(bare);
	bare = markup_only(html);
	g_assert_false(has(bare, "<script"));
	g_free(bare);

	/* A check's output is untrusted too, in Test now and in the history. */
	reply = parse(
		"{\"result\":\"true\",\"fired\":false,\"leaves\":["
		"{\"path\":\"when\",\"kind\":\"command\",\"result\":\"true\","
		"\"value\":{\"stdout\":\"<script>alert(7)</script>\"},"
		"\"consecutive\":1},"
		"{\"path\":\"w<i>\",\"kind\":\"url\",\"result\":\"error\","
		"\"value\":\"<img src=x onerror=alert(8)>\",\"consecutive\":0}]}");
	table = render(rb_render_test(reply));
	bare = markup_only(table);
	g_assert_false(has(bare, "<script"));
	g_assert_false(has(bare, "<img"));
	g_assert_false(has(bare, "<i>"));
	g_assert_true(has(table, "&lt;"));
	g_free(bare);

	hist = parse(
		"{\"id\":\"gate\",\"checks\":[{\"at\":1700000000000000,"
		"\"result\":\"true\",\"fired\":false,\"suppress\":\"edge\","
		"\"leaves\":[{\"path\":\"when\",\"kind\":\"command\","
		"\"result\":\"true\",\"value\":\"<script>alert(9)</script>\","
		"\"consecutive\":1}]}]}");
	history = render(rb_render_history("<b>gate</b>",
	                                   clawt_web_root(hist), "researcher"));
	bare = markup_only(history);
	g_assert_false(has(bare, "<script"));
	g_assert_false(has(bare, "<b>gate"));
	g_free(bare);
}

/* -- File content ----------------------------------------------------- */

/* Posts one file leaf, and returns the state read from it. */
static RbState *
file_state(const gchar *const *pairs)
{
	g_autoptr(GHashTable) form = form_new();
	guint i;

	put_routine(form);
	put_leaf(form, "w", "file", "path", "notes.org");

	for (i = 0; pairs[i] != NULL; i += 2) {
		g_autofree gchar *name = g_strdup_printf("w.f.%s", pairs[i]);

		put(form, name, pairs[i + 1]);
	}

	return rb_state_from_lookup(table_lookup, form);
}

static void
test_each_file_content_field_round_trips(void)
{
	static const gchar *const CASES[][7] = {
		{ "contains", "  - [ ] TODO ", "ignore_case", "true", NULL },
		{ "contains", "123", "ignore_case", "false", NULL },
		{ "matches", "^\\* (TODO|<a&\"b>) ", NULL },
		{ "lines_matching", "x{2,} ", "count", "3", "count_op", ">=" },
		{ "table", "org", "count", "1", "count_op", "gt" },
		{ "table", "markdown", NULL },
		{ "table", "csv", NULL },
		{ "json_path", "items.length >= 1", NULL },
		{ "yaml_path", "items.length gte 1", NULL }
	};
	guint c;

	for (c = 0; c < G_N_ELEMENTS(CASES); c++) {
		const gchar *pairs[8] = { NULL };
		g_autoptr(RbState) state = NULL;
		g_autoptr(RbState) yaml_state = NULL;
		g_autoptr(RbState) reopened = NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonNode) first = NULL;
		g_autoptr(JsonNode) second = NULL;
		g_autoptr(ClawtCondition) tree = NULL;
		g_autofree gchar *yaml = NULL;
		g_autofree gchar *html = NULL;
		JsonObject *when;
		guint i;

		for (i = 0; i < 7 && CASES[c][i] != NULL; i++)
			pairs[i] = CASES[c][i];

		state = file_state(pairs);
		first = rb_tree_normal(state->root, &error);
		g_assert_no_error(error);
		when = json_node_get_object(first);

		/* Every posted field reaches the daemon's object, as typed. */
		for (i = 0; pairs[i] != NULL; i += 2) {
			g_autofree gchar *got = NULL;

			g_assert_true(json_object_has_member(when, pairs[i]));
			got = rb_text_of_node(json_object_get_member(when, pairs[i]),
			                      RB_STR);
			g_assert_cmpstr(got, ==, pairs[i + 1]);
			g_assert_cmpstr(g_hash_table_lookup(state->root->fields,
			                                    pairs[i]),
			                ==, pairs[i + 1]);
		}

		/* The page has a control for each, and no field is "kept". */
		html = render(rb_render_view(state, "researcher"));

		for (i = 0; pairs[i] != NULL; i += 2) {
			g_autofree gchar *name = g_strdup_printf(
				"name=\"w.f.%s\"", pairs[i]);

			g_assert_true(has(html, name));
		}

		g_assert_false(has(html, "the form has no row for"));

		/* The JSON back into the builder. */
		reopened = rb_state_new();
		reopened->root = rb_node_from_json(first, 0);
		g_assert_null(reopened->root->extra);
		second = rb_tree_normal(reopened->root, &error);
		g_assert_no_error(error);
		g_assert_true(json_node_equal(first, second));

		/* And through the YAML box. */
		tree = clawt_condition_parse_json(first, "when", &error);
		g_assert_no_error(error);
		yaml = clawt_condition_to_yaml(tree, &error);
		g_assert_no_error(error);
		yaml_state = rb_state_new();
		rb_state_set_tree_from_yaml(yaml_state, yaml);
		g_assert_null(yaml_state->error);
		g_clear_pointer(&second, json_node_unref);
		second = rb_tree_normal(yaml_state->root, &error);
		g_assert_no_error(error);
		g_assert_true(json_node_equal(first, second));
	}
}

static void
test_an_invalid_regex_is_shown_on_its_row(void)
{
	static const gchar *const FIELDS[] = { "matches", "lines_matching" };
	guint f;

	for (f = 0; f < G_N_ELEMENTS(FIELDS); f++) {
		g_autoptr(GHashTable) form = form_new();
		g_autoptr(RbState) state = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *html = NULL;
		g_autofree gchar *want = g_strdup_printf(
			"when.all[1].not.%s: bad regex", FIELDS[f]);
		const gchar *row;
		const gchar *notice;
		RbNode *good;
		RbNode *bad;

		put_routine(form);
		put_group(form, "w", "all");
		put_leaf(form, "w.0", "file", "path", "a.org");
		put_leaf(form, "w.1", "file", "path", "b.org");
		put(form, "w.1.nots", "1");
		{
			g_autofree gchar *name = g_strdup_printf("w.1.f.%s",
			                                          FIELDS[f]);

			put(form, name, "(<unclosed&\"");
		}

		state = rb_state_from_lookup(table_lookup, form);
		g_assert_null(rb_payload(state, &error));
		g_assert_nonnull(error);
		g_assert_true(has(error->message, want));

		rb_set_error(state, error->message);
		good = g_ptr_array_index(state->root->children, 0);
		bad = g_ptr_array_index(state->root->children, 1);
		g_assert_null(state->root->error);
		g_assert_null(good->error);
		g_assert_cmpstr(bad->error, ==, error->message);

		/* Once at the top of the page, and once inside the second row. */
		html = render(rb_render_view(state, "researcher"));
		row = strstr(html, "name=\"w.1.k\"");
		g_assert_nonnull(row);
		notice = strstr(row, want);
		g_assert_nonnull(notice);
		g_assert_true(notice < strstr(row, "name=\"w.1.f.path\""));
		g_assert_true(has(html, "value=\"(&lt;unclosed&amp;&quot;\""));
	}

	/* A field error on a negated row names the same path. */
	{
		g_autoptr(GHashTable) form = form_new();
		g_autoptr(RbState) state = NULL;
		g_autoptr(GError) error = NULL;

		put_routine(form);
		put_leaf(form, "w", "file", "count", "many");
		put(form, "w.nots", "1");
		state = rb_state_from_lookup(table_lookup, form);
		g_assert_null(rb_payload(state, &error));
		rb_set_error(state, error->message);
		g_assert_nonnull(state->root->error);
	}
}

static void
test_a_regex_with_markup_characters_is_escaped(void)
{
	static const gchar *const REGEX = "<script>&\"quoted\">";
	const gchar *pairs[] = {
		"matches", REGEX, "lines_matching", REGEX, "contains", REGEX, NULL
	};
	g_autoptr(RbState) state = file_state(pairs);
	g_autofree gchar *html = render(rb_render_view(state, "researcher"));
	g_autofree gchar *bare = markup_only(html);

	g_assert_false(has(bare, "<script"));
	g_assert_true(has(html,
	                  "value=\"&lt;script&gt;&amp;&quot;quoted&quot;&gt;\""));
	g_assert_false(has(html, "value=\"<script>&\""));
}

static void
test_test_now_shows_the_content_count_and_lines(void)
{
	g_autoptr(JsonNode) reply = parse(
		"{\"result\":\"true\",\"leaves\":[{\"path\":\"when\","
		"\"kind\":\"file\",\"result\":\"true\",\"value\":{"
		"\"exists\":true,\"size\":40,\"content_count\":2,"
		"\"lines\":\"<script>a&b</script>\\n\\\"second\\\"\"},"
		"\"consecutive\":1}]}");
	g_autofree gchar *html = render(rb_render_test(reply));
	g_autofree gchar *bare = markup_only(html);

	g_assert_true(has(html, "Count: 2"));
	g_assert_true(has(html, "<pre"));
	g_assert_true(has(html, "&lt;script"));
	g_assert_true(has(html, "second"));
	g_assert_false(has(bare, "<script"));
	g_assert_false(has(html, "content_count"));
}

/* -- Test now --------------------------------------------------------- */

static void
test_test_now_posts_the_tree_and_draws_a_row_a_leaf(void)
{
	g_autoptr(GHashTable) form = form_new();
	g_autoptr(RbState) state = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *html = NULL;
	JsonObject *object;

	put_routine(form);
	put_group(form, "w", "all");
	put_leaf(form, "w.0", "command", "command", "uptime");
	put_leaf(form, "w.1", "mailbox", "agent", "researcher");
	put(form, "w.1.f.depth", "2");

	state = rb_state_from_lookup(table_lookup, form);
	payload = rb_test_payload(state, &error);
	g_assert_no_error(error);
	object = json_node_get_object(payload);

	/* routine.test takes the tree and the agent, and no id for a new one. */
	g_assert_cmpstr(json_object_get_string_member(object, "agent"), ==,
	                "researcher");
	g_assert_true(json_object_has_member(object, "when"));
	g_assert_false(json_object_has_member(object, "id"));

	/* Testing as nobody is refused here, before the daemon is asked. */
	g_hash_table_remove(form, "agent");
	g_clear_pointer(&state, rb_state_free);
	state = rb_state_from_lookup(table_lookup, form);
	g_clear_pointer(&payload, json_node_unref);
	payload = rb_test_payload(state, &error);
	g_assert_null(payload);

	/* A fixture reply: one row a leaf, the result, and what it did not do. */
	reply = parse(
		"{\"result\":\"error\",\"error\":\"when.all[1]: no such agent\","
		"\"fired\":false,\"prior\":{},\"leaves\":["
		"{\"path\":\"when.all[0]\",\"kind\":\"command\","
		"\"result\":\"true\",\"value\":{\"exit\":0,\"stdout\":\"up 3d\"},"
		"\"consecutive\":2},"
		"{\"path\":\"when.all[1]\",\"kind\":\"mailbox\","
		"\"result\":\"error\",\"value\":\"no such agent\","
		"\"consecutive\":0}]}");
	html = render(rb_render_test(reply));
	g_assert_true(has(html, "Test now"));
	g_assert_true(has(html, "nobody was woken"));
	g_assert_true(has(html, "when.all[0]"));
	g_assert_true(has(html, "when.all[1]"));
	g_assert_true(has(html, "mailbox"));
	g_assert_true(has(html, "up 3d"));
	g_assert_true(has(html, "no such agent"));
	g_assert_true(has(html, "badge-bad"));
	g_assert_true(has(html, "<table"));
}

/* -- History and the list --------------------------------------------- */

static void
test_the_history_is_a_table_and_the_list_names_the_last_check(void)
{
	g_autoptr(JsonNode) hist = parse(
		"{\"id\":\"gate\",\"checks\":["
		"{\"at\":1700000000000000,\"result\":\"false\",\"fired\":false,"
		"\"leaves\":[{\"path\":\"when\",\"kind\":\"file\","
		"\"result\":\"false\",\"value\":\"missing\",\"consecutive\":0}]},"
		"{\"at\":1700000060000000,\"result\":\"true\",\"fired\":true,"
		"\"leaves\":[]},"
		"{\"at\":1700000120000000,\"result\":\"true\",\"fired\":false,"
		"\"suppress\":\"cooldown\",\"leaves\":[]}]}");
	g_autofree gchar *html = NULL;
	const gchar *result = NULL;
	gint64 last_at = 0;
	gint64 fired_at = 0;
	const gchar *cooldown;
	const gchar *newest;
	const gchar *oldest;

	html = render(rb_render_history("gate", clawt_web_root(hist),
	                                "researcher"));
	g_assert_true(has(html, "<table"));
	g_assert_true(has(html, "cooldown"));
	g_assert_true(has(html, "missing"));

	/* Newest first. */
	cooldown = strstr(html, "cooldown");
	newest = cooldown;
	oldest = strstr(html, "missing");
	g_assert_nonnull(newest);
	g_assert_nonnull(oldest);
	g_assert_true(newest < oldest);

	/* The list line: the newest check, its result, the last that fired. */
	rb_history_summary(clawt_web_root(hist), &last_at, &result, &fired_at);
	g_assert_cmpint(last_at, ==, 1700000120000000);
	g_assert_cmpstr(result, ==, "true");
	g_assert_cmpint(fired_at, ==, 1700000060000000);

	{
		g_autoptr(JsonNode) none = parse("{\"id\":\"x\",\"checks\":[]}");

		rb_history_summary(clawt_web_root(none), &last_at, &result,
		                   &fired_at);
		g_assert_cmpint(last_at, ==, 0);
		g_assert_null(result);
		g_assert_cmpint(fired_at, ==, 0);
	}

	{
		g_autoptr(HtmxElement) empty = rb_render_history(
			"x", clawt_web_root(hist), "researcher");

		g_assert_nonnull(empty);
	}
}

/* -- CSRF ------------------------------------------------------------- */

/*
 * Every write goes through main.c's same-origin middleware, which asks
 * this.  The builder's one POST is an ordinary form post, so a cross-site
 * one is refused like the rest, and the form never uses GET to change
 * anything.
 */
static void
test_the_builders_post_is_a_write_the_origin_check_covers(void)
{
	g_autoptr(RbState) state = rb_state_blank("researcher");
	g_autofree gchar *html = render(rb_render_view(state, "researcher"));

	g_assert_true(clawt_web_write_is_cross_site(
		HTMX_METHOD_POST, "cross-site", "http://evil.example",
		NULL, "clawt.local"));
	g_assert_false(clawt_web_write_is_cross_site(
		HTMX_METHOD_POST, "same-origin", "http://clawt.local",
		NULL, "clawt.local"));

	g_assert_true(has(html, "method=\"post\""));
	g_assert_false(has(html, "method=\"get\""));
	g_assert_false(has(html, "<script"));
}

/* -- The edit page reads a routine from routine.list ------------------ */

static void
test_an_existing_routine_opens_in_the_builder(void)
{
	g_autoptr(JsonNode) listing = parse(
		"{\"routines\":[{\"id\":\"gate\",\"agent\":\"researcher\","
		"\"kind\":\"conditional\",\"every\":\"10m\",\"fire\":\"while_true\","
		"\"once\":true,\"max_runs_per_day\":3,\"instructions\":\"Look\","
		"\"when\":{\"all\":[{\"kind\":\"command\",\"command\":\"true\"},"
		"{\"not\":{\"kind\":\"file\",\"path\":\"run/x\","
		"\"exists\":true}}]}}]}");
	JsonObject *routine = rb_find_routine(listing, "gate");
	g_autoptr(RbState) state = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autofree gchar *html = NULL;

	g_assert_nonnull(routine);
	state = rb_state_from_routine(routine);
	g_assert_cmpstr(state->editing, ==, "gate");
	g_assert_cmpuint(state->root->children->len, ==, 2);
	g_assert_cmpuint(((RbNode *)g_ptr_array_index(state->root->children,
	                                              1))->nots, ==, 1);

	html = render(rb_render_view(state, "researcher"));
	g_assert_true(has(html, "name=\"editing\""));
	g_assert_true(has(html, "name=\"w.1.not\""));
	g_assert_true(has(html, "value=\"run/x\""));

	/* Saved untouched, it says which routine and nothing about it. */
	payload = rb_payload(state, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_object_get_size(json_node_get_object(payload)),
	                 ==, 1);

	/* Unticked, `once` is said to be off: silence would keep it on. */
	g_hash_table_insert(state->meta, g_strdup("once"), g_strdup(""));
	g_clear_pointer(&payload, json_node_unref);
	payload = rb_payload(state, &error);
	g_assert_no_error(error);
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(payload), "once"));
	g_assert_cmpuint(json_object_get_size(json_node_get_object(payload)),
	                 ==, 2);
	g_assert_null(rb_find_routine(listing, "nope"));
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/web-routines-conditional/form-matches-cli",
	                test_the_form_makes_the_same_json_as_the_cli);
	g_test_add_func("/web-routines-conditional/no-script-round-trip",
	                test_add_and_remove_rows_round_trip_without_script);
	g_test_add_func("/web-routines-conditional/yaml-round-trip",
	                test_the_yaml_view_round_trips_through_the_engine);
	g_test_add_func("/web-routines-conditional/escaping",
	                test_hostile_text_is_escaped_everywhere_it_is_drawn);
	g_test_add_func("/web-routines-conditional/file-content-round-trip",
	                test_each_file_content_field_round_trips);
	g_test_add_func("/web-routines-conditional/file-content-bad-regex",
	                test_an_invalid_regex_is_shown_on_its_row);
	g_test_add_func("/web-routines-conditional/file-content-escaping",
	                test_a_regex_with_markup_characters_is_escaped);
	g_test_add_func("/web-routines-conditional/file-content-test-now",
	                test_test_now_shows_the_content_count_and_lines);
	g_test_add_func("/web-routines-conditional/test-now",
	                test_test_now_posts_the_tree_and_draws_a_row_a_leaf);
	g_test_add_func("/web-routines-conditional/history-and-list",
	                test_the_history_is_a_table_and_the_list_names_the_last_check);
	g_test_add_func("/web-routines-conditional/csrf",
	                test_the_builders_post_is_a_write_the_origin_check_covers);
	g_test_add_func("/web-routines-conditional/edit-existing",
	                test_an_existing_routine_opens_in_the_builder);

	return g_test_run();
}
