/*
 * test-office-restyle.c - A world pack redrawn by PixelLab and Meshy
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The pure half runs on the shipped modern-office pack, read from the
 * source tree.  The daemon half restyles that pack end to end against a
 * mock of both services behind the media_client_factory seam, and checks
 * the result the way the office will: it loads, every checksum holds,
 * the map is untouched and the furniture points at its models.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "office/clawt-office-world.h"

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#ifdef CLAWT_HAVE_POPPLER
#include <cairo.h>
#endif

/* A 32x32 PNG: one tile, as PixelLab draws it. */
#define TILE_PNG "iVBORw0KGgoAAAANSUhEUgAAACAAAAAgCAYAAABzenr0AAAAKklEQVR4nO3OMQ0AAAACIPuX1hg+jAIkPRMQEBAQEBAQEBAQEBAQEHgHBlfR+GotGw+YAAAAAElFTkSuQmCC"

static gchar *
shipped_from(const gchar *world, const gchar *file)
{
	g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES, "..", "..", "data",
	                                          "office", "worlds", world, file, NULL);
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

static gchar *
shipped(const gchar *file)
{
	return shipped_from("modern-office", file);
}

/* The kind called @name, or NULL. */
static JsonObject *
kind_named(JsonArray *kinds, const gchar *name)
{
	guint i;

	for (i = 0; i < json_array_get_length(kinds); i++) {
		JsonObject *kind = json_array_get_object_element(kinds, i);

		if (g_strcmp0(json_object_get_string_member(kind, "name"), name) == 0)
			return kind;
	}
	return NULL;
}

/* ── The pure half ───────────────────────────────────────────────── */

static void
test_kinds(void)
{
	g_autofree gchar *manifest = shipped("office.yaml");
	g_autofree gchar *tmj = shipped("map.tmj");
	g_autofree gchar *level = shipped("office.rlevel");
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonArray) kinds = clawt_office_restyle_kinds(manifest, tmj, level, &error);

	g_assert_no_error(error);
	g_assert_nonnull(kinds);

	/* a desk is furniture with one node: a model can stand in for it */
	g_assert_nonnull(kind_named(kinds, "desk"));
	g_assert_true(json_object_get_boolean_member(kind_named(kinds, "desk"), "model"));
	g_assert_false(json_object_get_boolean_member(kind_named(kinds, "desk"), "floor"));
	g_assert_cmpint(json_object_get_int_member(kind_named(kinds, "desk"), "gid"), ==, 5);

	/* carpet is floor; a booth is four nodes; a wall is the building */
	g_assert_true(json_object_get_boolean_member(kind_named(kinds, "carpet"), "floor"));
	g_assert_false(json_object_get_boolean_member(kind_named(kinds, "booth"), "model"));
	g_assert_false(json_object_get_boolean_member(kind_named(kinds, "wall"), "model"));
	/* a wall fills its cell: asked for with no background it came back blank */
	g_assert_true(json_object_get_boolean_member(kind_named(kinds, "wall"), "structure"));
	g_assert_false(json_object_get_boolean_member(kind_named(kinds, "desk"), "structure"));

	/* a kind the map never uses is not drawn */
	g_assert_null(kind_named(kinds, "empty"));
}

/*
 * The island's huts are walled in thatch, one level node per wall cell
 * like any wall: taken for furniture, Meshy would be asked for a model
 * of a wall and the hut rebuilt from a hundred of them.  Its palms are
 * one node each, so a restyle can make a palm a palm.
 */
static void
test_kinds_island(void)
{
	g_autofree gchar *manifest = shipped_from("tropical-island", "office.yaml");
	g_autofree gchar *tmj = shipped_from("tropical-island", "map.tmj");
	g_autofree gchar *level = shipped_from("tropical-island", "office.rlevel");
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonArray) kinds = clawt_office_restyle_kinds(manifest, tmj, level, &error);

	g_assert_no_error(error);
	g_assert_nonnull(kinds);
	g_assert_true(json_object_get_boolean_member(kind_named(kinds, "thatch wall"), "structure"));
	g_assert_false(json_object_get_boolean_member(kind_named(kinds, "thatch wall"), "model"));
	g_assert_true(json_object_get_boolean_member(kind_named(kinds, "palm tree"), "model"));
	g_assert_true(json_object_get_boolean_member(kind_named(kinds, "hammock"), "model"));
	g_assert_true(json_object_get_boolean_member(kind_named(kinds, "sand"), "floor"));
	g_assert_true(json_object_get_boolean_member(kind_named(kinds, "shallow water"), "floor"));
}

static void
test_kinds_need_names(void)
{
	g_autofree gchar *tmj = shipped("map.tmj");
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonArray) kinds = clawt_office_restyle_kinds("name: old\nlicense: CC0-1.0\n",
	                                                        tmj, NULL, &error);

	g_assert_null(kinds);
	g_assert_nonnull(strstr(error->message, "names no tiles"));
}

static void
test_level(void)
{
	g_autofree gchar *tmj = shipped("map.tmj");
	g_autofree gchar *level = shipped("office.rlevel");
	g_autoptr(JsonObject) models = json_object_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	guint before;
	guint after;

	json_object_set_string_member(models, "5", "models/desk.glb");
	out = clawt_office_restyle_level(level, tmj, models, &error);
	g_assert_no_error(error);
	g_assert_nonnull(out);

	/* every desk node is the model; every other node is still a primitive */
	after = clawt_test_count_substrings(out, "models/desk.glb");
	g_assert_cmpuint(after, >, 0);
	g_assert_cmpuint(clawt_test_count_substrings(out, "mesh-asset"), ==, after);
	before = clawt_test_count_substrings(level, "primitive: cube");
	g_assert_cmpuint(clawt_test_count_substrings(out, "primitive: cube"), ==,
	                 before - after);
}

static void
test_prompt(void)
{
	g_autoptr(JsonObject) floor = json_object_new();
	g_autoptr(JsonObject) desk = json_object_new();
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *c = NULL;

	json_object_set_string_member(floor, "name", "carpet");
	json_object_set_boolean_member(floor, "floor", TRUE);
	json_object_set_string_member(desk, "name", "desk");
	json_object_set_boolean_member(desk, "floor", FALSE);

	a = clawt_office_restyle_prompt(floor, "neon", FALSE);
	b = clawt_office_restyle_prompt(desk, "neon", FALSE);
	c = clawt_office_restyle_prompt(desk, "neon", TRUE);
	/*
	 * Each says what it must not be: from "a carpet seen from above, for a
	 * top-down pixel-art office game" PixelLab drew whole little offices
	 */
	g_assert_nonnull(strstr(a, "seamless carpet floor texture"));
	g_assert_nonnull(strstr(a, "no furniture"));
	g_assert_nonnull(strstr(b, "One single desk"));
	g_assert_nonnull(strstr(b, "no other furniture"));
	g_assert_nonnull(strstr(b, "neon"));
	g_assert_null(strstr(b, "office"));
	g_assert_nonnull(strstr(c, "desk for an office"));
	g_assert_nonnull(strstr(c, "neon"));

	/* a wall is a texture, not a thing standing in a room */
	{
		g_autoptr(JsonObject) wall = json_object_new();
		g_autofree gchar *w = NULL;

		json_object_set_string_member(wall, "name", "wall");
		json_object_set_boolean_member(wall, "floor", FALSE);
		w = clawt_office_restyle_prompt(wall, "neon", FALSE);
		g_assert_nonnull(strstr(w, "flat wall texture"));
		g_assert_nonnull(strstr(w, "no furniture"));
	}
}

#ifdef CLAWT_HAVE_POPPLER
/* Writes a PNG cairo hands over into the GByteArray it is given. */
static cairo_status_t
append_png(void *closure, const unsigned char *data, unsigned int length)
{
	g_byte_array_append(closure, data, length);
	return CAIRO_STATUS_SUCCESS;
}
#endif

/*
 * The tile a restyle starts from: one slot of the base sheet, scaled up
 * without smoothing.  A sheet of two 8-pixel tiles, red then blue.
 */
static void
test_cut(void)
{
#ifdef CLAWT_HAVE_POPPLER
	cairo_surface_t *sheet = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 8);
	cairo_t *cr = cairo_create(sheet);
	GByteArray *png = g_byte_array_new();
	g_autoptr(GBytes) base = NULL;
	g_autoptr(GBytes) cell = NULL;
	g_autoptr(GBytes) none = NULL;
	g_autoptr(GError) error = NULL;
	cairo_surface_t *got;
	guint32 *pixels;

	cairo_set_source_rgb(cr, 1, 0, 0);
	cairo_rectangle(cr, 0, 0, 8, 8);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 0, 0, 1);
	cairo_rectangle(cr, 8, 0, 8, 8);
	cairo_fill(cr);
	cairo_destroy(cr);
	cairo_surface_write_to_png_stream(sheet, append_png, png);
	cairo_surface_destroy(sheet);
	base = g_byte_array_free_to_bytes(png);

	cell = clawt_office_restyle_cut(base, 8, 2, 2, 32, &error);
	g_assert_no_error(error);
	g_assert_nonnull(cell);

	/* 32 a side, and blue all the way to its edges */
	{
		gchar *tmp = NULL;
		gint fd = g_file_open_tmp("clawt-cut-XXXXXX.png", &tmp, NULL);

		g_assert_cmpint(fd, >=, 0);
		close(fd);
		g_assert_true(g_file_set_contents(tmp, g_bytes_get_data(cell, NULL),
		                                  (gssize)g_bytes_get_size(cell), NULL));
		got = cairo_image_surface_create_from_png(tmp);
		g_unlink(tmp);
		g_free(tmp);
	}
	g_assert_cmpint(cairo_image_surface_get_width(got), ==, 32);
	g_assert_cmpint(cairo_image_surface_get_height(got), ==, 32);
	cairo_surface_flush(got);
	pixels = (guint32 *)cairo_image_surface_get_data(got);
	g_assert_cmphex(pixels[0] & 0xffffff, ==, 0x0000ff);
	g_assert_cmphex(pixels[32 * 31 + 31] & 0xffffff, ==, 0x0000ff);
	cairo_surface_destroy(got);

	/* a tile the sheet does not have is refused, not cut from nothing */
	none = clawt_office_restyle_cut(base, 8, 2, 3, 32, &error);
	g_assert_null(none);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
#else
	g_test_skip("built without cairo (POPPLER=1)");
#endif
}

/* ── A mock of both services ─────────────────────────────────────── */

typedef struct {
	GObject parent_instance;
	guint   submits;
	guint   tiles;        /* tile requests */
	guint   started_from; /* tile requests carrying their base tile */
} MockMedia;

typedef struct {
	GObjectClass parent_class;
} MockMediaClass;

static void mock_media_iface_init(AiMediaGeneratorInterface *iface);

G_DEFINE_TYPE_WITH_CODE(MockMedia, mock_media, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_MEDIA_GENERATOR,
                                              mock_media_iface_init))

static MockMedia *the_mock;

static void
mock_media_init(MockMedia *self)
{
	(void)self;
}

static void
mock_media_class_init(MockMediaClass *klass)
{
	(void)klass;
}

static void
mock_submit_async(AiMediaGenerator *self, AiMediaRequest *request,
                  GCancellable *cancellable, GAsyncReadyCallback callback,
                  gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	g_autofree gchar *json = ai_media_request_to_json(request);

	((MockMedia *)self)->submits++;
	if (strstr(json, "text-to-3d") == NULL)
		((MockMedia *)self)->tiles++;
	if (strstr(json, "\"init_image\"") != NULL &&
	    strstr(json, "\"init_image_strength\"") != NULL)
		((MockMedia *)self)->started_from++;
	g_task_return_pointer(task, g_strdup(strstr(json, "text-to-3d") != NULL
	                                     ? "text-to-3d:p:r" : "sync:1"), g_free);
}

static gchar *
mock_submit_finish(AiMediaGenerator *self, GAsyncResult *result, GError **error)
{
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
mock_poll_async(AiMediaGenerator *self, const gchar *job_id,
                GCancellable *cancellable, GAsyncReadyCallback callback,
                gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	AiMediaJob *job = ai_media_job_new(job_id, AI_MEDIA_JOB_STATE_DONE);

	/* a cent a job, so what a restyle spent can be read back */
	ai_media_job_set_cost_micro_usd(job, 10000);
	if (g_str_has_prefix(job_id, "text-to-3d:"))
		ai_media_job_add_named_result(job, "glb",
		                              "data:model/gltf-binary;base64,Z2xURgIAAAA=");
	else
		ai_media_job_add_named_result(job, "image", "data:image/png;base64," TILE_PNG);
	g_task_return_pointer(task, job, g_object_unref);
}

static AiMediaJob *
mock_poll_finish(AiMediaGenerator *self, GAsyncResult *result, GError **error)
{
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
mock_download_async(AiMediaGenerator *self, const gchar *url,
                    GCancellable *cancellable, GAsyncReadyCallback callback,
                    gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	const gchar *comma = strchr(url, ',');
	gsize length = 0;
	guchar *data = g_base64_decode(comma != NULL ? comma + 1 : "", &length);

	g_task_return_pointer(task, g_bytes_new_take(data, length),
	                      (GDestroyNotify)g_bytes_unref);
}

static GBytes *
mock_download_finish(AiMediaGenerator *self, GAsyncResult *result, GError **error)
{
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
mock_media_iface_init(AiMediaGeneratorInterface *iface)
{
	iface->submit_async = mock_submit_async;
	iface->submit_finish = mock_submit_finish;
	iface->poll_async = mock_poll_async;
	iface->poll_finish = mock_poll_finish;
	iface->download_async = mock_download_async;
	iface->download_finish = mock_download_finish;
}

static AiMediaGenerator *
mock_factory(ClawtDaemon *self, const gchar *service)
{
	(void)self;
	(void)service;
	return the_mock != NULL ? g_object_ref(AI_MEDIA_GENERATOR(the_mock)) : NULL;
}

/* ── The daemon ──────────────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
} Fixture;

static void
setup(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-restyle-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"office:\n  enabled: true\n"
		"  world_dirs: [\"%s/../../data/office/worlds\"]\n"
		"agents:\n  - id: kudu\n    runtime:\n      autostart: false\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, CLAWT_TEST_FIXTURES);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));
	fixture->daemon->media_client_factory = mock_factory;
	fixture->daemon->office_generate_poll_ms = 5;
}

static void
teardown(Fixture *fixture)
{
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

static JsonNode *
request(Fixture *fixture, const gchar *kind, JsonNode *payload)
{
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "r1");

	clawt_ipc_frame_set_payload(frame, payload);
	return clawt_daemon_handle_request(fixture->daemon, frame);
}

static JsonNode *
restyle(Fixture *fixture, const gchar *base, const gchar *name, const gchar *style,
        gboolean three_d)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "base");
	json_builder_add_string_value(builder, base);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, name);
	json_builder_set_member_name(builder, "style");
	json_builder_add_string_value(builder, style);
	json_builder_set_member_name(builder, "three_d");
	json_builder_add_boolean_value(builder, three_d);
	json_builder_end_object(builder);
	return request(fixture, "office.world.restyle", json_builder_get_root(builder));
}

static gboolean
on_watchdog(gpointer data)
{
	(void)data;
	g_error("the restyle did not finish");
	return G_SOURCE_REMOVE;
}

/* Approves the card and waits for the world to appear. */
static gchar *
approve_and_wait(Fixture *fixture, const gchar *decision, const gchar *name)
{
	g_autofree gchar *made = g_build_filename(fixture->daemon->state_dir, "office",
	                                          "worlds", name, "office.yaml", NULL);
	g_autoptr(JsonNode) reply = request(fixture, "decision.answer",
		clawt_ipc_payload_new("decision", decision, "answer", "approve", NULL));
	GSource *watchdog = g_timeout_source_new_seconds(30);

	g_assert_false(clawt_ipc_frame_is_error(reply));
	g_source_set_callback(watchdog, on_watchdog, NULL, NULL);
	g_source_attach(watchdog, fixture->context);
	while (!g_file_test(made, G_FILE_TEST_EXISTS))
		g_main_context_iteration(fixture->context, TRUE);
	g_source_destroy(watchdog);
	g_source_unref(watchdog);

	return g_path_get_dirname(made);
}

/*
 * Restyled end to end: asked first and nothing spent; then a world that
 * loads with every checksum holding, the map untouched, the furniture
 * pointing at its models, and a licence that is not the base's CC0.
 */
static void
test_restyle(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) asked = NULL;
	g_autoptr(ClawtOfficeWorld) world = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *base_map = shipped("map.tmj");
	g_autofree gchar *map = NULL;
	g_autofree gchar *level = NULL;
	g_autofree gchar *path = NULL;
	const gchar *decision;
	guint before;

	the_mock = g_object_new(mock_media_get_type(), NULL);
	setup(&fixture);

	if (!clawt_office_sheet_available()) {
		/* without cairo the tiles are refused up front, naming why */
		asked = restyle(&fixture, "modern-office", "neon", "neon signs", FALSE);
		g_assert_true(clawt_ipc_frame_is_error(asked));
		teardown(&fixture);
		g_clear_object(&the_mock);
		return;
	}

	asked = restyle(&fixture, "modern-office", "neon", "neon signs", TRUE);
	if (clawt_ipc_frame_is_error(asked)) {
		g_autofree gchar *text = json_to_string(asked, FALSE);

		g_test_message("refused: %s", text);
	}
	g_assert_false(clawt_ipc_frame_is_error(asked));
	decision = json_object_get_string_member(
		clawt_ipc_frame_get_payload(asked), "decision");
	g_assert_true(g_str_has_prefix(decision, "office-generate-restyle-neon:"));
	g_assert_cmpuint(the_mock->submits, ==, 0);

	dir = approve_and_wait(&fixture, decision, "neon");
	world = clawt_office_world_load(dir, &error);
	g_assert_no_error(error);
	g_assert_nonnull(world);
	g_assert_true(clawt_office_world_verify_assets(world, &error));
	g_assert_no_error(error);
	g_assert_null(strstr(clawt_office_world_get_license(world), "CC0"));

	/* the map is the base's, byte for byte: the layout is kept */
	path = g_build_filename(dir, "map.tmj", NULL);
	g_assert_true(g_file_get_contents(path, &map, NULL, NULL));
	g_assert_cmpstr(map, ==, base_map);

	g_free(path);
	path = g_build_filename(dir, "office.rlevel", NULL);
	g_assert_true(g_file_get_contents(path, &level, NULL, NULL));
	g_assert_nonnull(strstr(level, "models/desk.glb"));
	g_free(path);
	path = g_build_filename(dir, "models", "desk.glb", NULL);
	g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));
	g_free(path);
	path = g_build_filename(dir, "provenance.yaml", NULL);
	g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));

	/* every tile was started from its own tile in the base sheet */
	if (clawt_office_sheet_available()) {
		g_assert_cmpuint(the_mock->tiles, >, 0);
		g_assert_cmpuint(the_mock->started_from, ==, the_mock->tiles);
	}

	/*
	 * Asked again under the same name, once the world is moved aside:
	 * the parts are kept, so the card says so and nothing is bought twice.
	 */
	before = the_mock->submits;
	g_assert_cmpuint(before, >, 0);
	{
		g_autoptr(JsonNode) again = NULL;
		g_autoptr(ClawtDecision) card = NULL;
		g_autofree gchar *worlds = g_path_get_dirname(dir);
		const gchar *id;

		clawt_test_remove_tree(dir);
		again = restyle(&fixture, "modern-office", "neon", "neon signs", TRUE);
		g_assert_false(clawt_ipc_frame_is_error(again));
		id = json_object_get_string_member(
			clawt_ipc_frame_get_payload(again), "decision");
		card = clawt_decision_store_get(fixture.daemon->decisions, id);
		g_assert_nonnull(card);
		g_assert_nonnull(strstr(clawt_decision_get_question(card), "already made"));
		g_free(approve_and_wait(&fixture, id, "neon"));
		g_assert_cmpuint(the_mock->submits, ==, before);
		(void)worlds;
	}

	teardown(&fixture);
	g_clear_object(&the_mock);
}

/*
 * One assembly per world name at a time (VENTURE #906 item 4).  Two
 * restyles of one name reached assembly together, on workers, and
 * interleaved on one .NAME.making directory.  With the name held -- as
 * a first restyle still assembling holds it -- an approved one is told
 * so and makes nothing.
 */
static void
on_restyle_message(const gchar *domain, GLogLevelFlags level,
                   const gchar *message, gpointer data)
{
	(void)domain;
	(void)level;
	if (strstr(message, "another restyle of that name is being put together"))
		*(gboolean *)data = TRUE;
}

static void
test_one_assembly_per_name(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) asked = NULL;
	g_autofree gchar *made = NULL;
	GSource *watchdog;
	gboolean told = FALSE;
	const gchar *decision;
	guint handler;

	the_mock = g_object_new(mock_media_get_type(), NULL);
	setup(&fixture);
	if (!clawt_office_sheet_available()) {
		teardown(&fixture);
		g_clear_object(&the_mock);
		g_test_skip("no cairo: the tiles are refused up front");
		return;
	}

	asked = restyle(&fixture, "modern-office", "held", "held style", TRUE);
	g_assert_false(clawt_ipc_frame_is_error(asked));
	decision = json_object_get_string_member(
		clawt_ipc_frame_get_payload(asked), "decision");

	g_assert_true(clawt_daemon_office_restyle_claim(fixture.daemon, "held"));
	g_assert_false(clawt_daemon_office_restyle_claim(fixture.daemon, "held"));

	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_MESSAGE,
	                            on_restyle_message, &told);
	{
		g_autoptr(JsonNode) reply = request(&fixture, "decision.answer",
			clawt_ipc_payload_new("decision", decision, "answer", "approve",
			                      NULL));

		g_assert_false(clawt_ipc_frame_is_error(reply));
	}

	watchdog = g_timeout_source_new_seconds(30);
	g_source_set_callback(watchdog, on_watchdog, NULL, NULL);
	g_source_attach(watchdog, fixture.context);
	while (!told)
		g_main_context_iteration(fixture.context, TRUE);
	g_source_destroy(watchdog);
	g_source_unref(watchdog);
	g_log_remove_handler("Clawtilla", handler);

	made = g_build_filename(fixture.daemon->state_dir, "office", "worlds", "held",
	                        NULL);
	g_assert_false(g_file_test(made, G_FILE_TEST_EXISTS));

	clawt_daemon_office_restyle_release(fixture.daemon, "held");
	g_assert_true(clawt_daemon_office_restyle_claim(fixture.daemon, "held"));
	clawt_daemon_office_restyle_release(fixture.daemon, "held");

	teardown(&fixture);
	g_clear_object(&the_mock);
}

/* What is refused, where whoever asked reads it. */
static void
test_refusals(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) taken = NULL;
	g_autoptr(JsonNode) no_style = NULL;
	g_autoptr(JsonNode) no_base = NULL;
	g_autoptr(JsonNode) bad_name = NULL;

	the_mock = g_object_new(mock_media_get_type(), NULL);
	setup(&fixture);

	taken = restyle(&fixture, "modern-office", "cozy-town", "x", FALSE);
	no_style = restyle(&fixture, "modern-office", "fresh", "", FALSE);
	no_base = restyle(&fixture, "nowhere", "fresh", "x", FALSE);
	bad_name = restyle(&fixture, "modern-office", "../up", "x", FALSE);
	g_assert_true(clawt_ipc_frame_is_error(taken));
	g_assert_true(clawt_ipc_frame_is_error(no_style));
	g_assert_true(clawt_ipc_frame_is_error(no_base));
	g_assert_true(clawt_ipc_frame_is_error(bad_name));
	g_assert_cmpuint(the_mock->submits, ==, 0);

	teardown(&fixture);
	g_clear_object(&the_mock);
}


/* A model's size from a hand-made GLB: POSITION bounds, nothing else read. */
static GBytes *
glb_with_bounds(const gchar *min, const gchar *max)
{
	g_autofree gchar *json = g_strdup_printf(
		"{\"asset\":{\"version\":\"2.0\"},\"meshes\":[{\"primitives\":[{\"attributes\":"
		"{\"POSITION\":0}}]}],\"accessors\":[{\"count\":3,\"type\":\"VEC3\","
		"\"componentType\":5126,\"min\":%s,\"max\":%s}]}", min, max);
	GByteArray *glb = g_byte_array_new();
	guint32 json_len = (guint32)((strlen(json) + 3) & ~3u);
	guint32 total = 12 + 8 + json_len;
	guint8 header[12] = { 'g', 'l', 'T', 'F', 2, 0, 0, 0 };
	guint8 chunk[8] = { 0, 0, 0, 0, 'J', 'S', 'O', 'N' };
	guint i;

	for (i = 0; i < 4; i++) {
		header[8 + i] = (guint8)(total >> (8 * i));
		chunk[i] = (guint8)(json_len >> (8 * i));
	}
	g_byte_array_append(glb, header, sizeof(header));
	g_byte_array_append(glb, chunk, sizeof(chunk));
	g_byte_array_append(glb, (const guint8 *)json, (guint)strlen(json));
	while (glb->len < total)
		g_byte_array_append(glb, (const guint8 *)" ", 1);
	return g_byte_array_free_to_bytes(glb);
}

static void
test_model_size(void)
{
	g_autoptr(GBytes) glb = glb_with_bounds("[-5.25,0,-5.5]", "[5.25,20,5.5]");
	g_autoptr(GBytes) junk = g_bytes_new_static("not a model", 11);
	g_autoptr(GError) error = NULL;
	gdouble w = 0.0;
	gdouble h = 0.0;
	gdouble d = 0.0;

	g_assert_true(clawt_office_restyle_model_size(glb, &w, &h, &d, &error));
	g_assert_no_error(error);
	g_assert_cmpfloat_with_epsilon(w, 10.5, 1e-9);
	g_assert_cmpfloat_with_epsilon(h, 20.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(d, 11.0, 1e-9);

	g_assert_false(clawt_office_restyle_model_size(junk, &w, &h, &d, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
}

/* Meshy's real guesses: a 20 m palm, a 0.36 m desk, a desk that fits. */
static void
test_fit_scale(void)
{
	/* too wide: held to a cell and a half */
	g_assert_cmpfloat_with_epsilon(clawt_office_restyle_fit_scale(10.5, 11.0, 0.9),
	                               CLAWT_OFFICE_RESTYLE_MAX_SPAN / 11.0, 1e-9);
	/* under half the base primitive: grown to most of it */
	g_assert_cmpfloat_with_epsilon(clawt_office_restyle_fit_scale(0.36, 0.35, 0.95),
	                               0.95 * 0.8 / 0.36, 1e-9);
	/* in the band: its own size */
	g_assert_cmpfloat(clawt_office_restyle_fit_scale(1.56, 0.66, 0.95), ==, 1.0);
	/* nothing to measure: left alone */
	g_assert_cmpfloat(clawt_office_restyle_fit_scale(0.0, 0.0, 0.95), ==, 1.0);
}

/* A model given its size is scaled per node; a bare path stays at 1. */
static void
test_level_fits(void)
{
	g_autofree gchar *tmj = shipped("map.tmj");
	g_autofree gchar *level = shipped("office.rlevel");
	g_autoptr(JsonObject) models = json_object_new();
	JsonObject *spec = json_object_new();
	JsonArray *size = json_array_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;

	json_array_add_double_element(size, 20.0);
	json_array_add_double_element(size, 1.0);
	json_array_add_double_element(size, 20.0);
	json_object_set_string_member(spec, "asset", "models/desk.glb");
	json_object_set_array_member(spec, "size", size);
	json_object_set_object_member(models, "5", spec);
	out = clawt_office_restyle_level(level, tmj, models, &error);
	g_assert_no_error(error);
	g_assert_nonnull(out);
	g_assert_cmpuint(clawt_test_count_substrings(out, "models/desk.glb"), >, 0);
	/* 1.6 / 20 = 0.08 on every axis of every desk */
	g_assert_cmpuint(clawt_test_count_substrings(out, "- 0.08\n"), >=,
	                 3 * clawt_test_count_substrings(out, "models/desk.glb"));
}

/* The building takes the new tiles' colours; models and other nodes do not. */
static void
test_level_colors(void)
{
	g_autofree gchar *tmj = shipped("map.tmj");
	g_autofree gchar *level = shipped("office.rlevel");
	g_autoptr(GHashTable) colors = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(JsonObject) models = json_object_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *modelled = NULL;
	g_autofree gchar *out = NULL;

	/* the modern office: wall is gid 4, carpet gid 1, booth gid 13 */
	g_hash_table_insert(colors, GUINT_TO_POINTER(4), GUINT_TO_POINTER(0x336699u));
	g_hash_table_insert(colors, GUINT_TO_POINTER(1), GUINT_TO_POINTER(0xff0000u));
	g_hash_table_insert(colors, GUINT_TO_POINTER(13), GUINT_TO_POINTER(0x00ff00u));
	json_object_set_string_member(models, "5", "models/desk.glb");
	modelled = clawt_office_restyle_level(level, tmj, models, &error);
	g_assert_no_error(error);
	out = clawt_office_restyle_level_colors(modelled, tmj, colors, &error);
	g_assert_no_error(error);
	g_assert_nonnull(out);

	/* the walls: 0x33/255 = 0.2, 0x66/255 = 0.4, 0x99/255 = 0.6 */
	g_assert_cmpuint(clawt_test_count_substrings(out, "- 0.2\n      - 0.4\n      - 0.6\n"),
	                 >, 10);
	/* the ground, from the map's corner -- carpet -- is red */
	g_assert_nonnull(strstr(out, "name: Ground"));
	g_assert_cmpuint(clawt_test_count_substrings(out, "- 1\n      - 0\n      - 0\n"), >, 0);
	/* the models are untouched */
	g_assert_cmpuint(clawt_test_count_substrings(out, "models/desk.glb"), ==,
	                 clawt_test_count_substrings(modelled, "models/desk.glb"));
	/*
	 * Every part of every booth -- `T<x>-<y>-back`, `-left`, `-right` --
	 * takes its cell's colour: matching exact cells only left them all
	 * in the base pack's blue on every hd world.
	 */
	g_assert_cmpuint(clawt_test_count_substrings(out, "- 0\n      - 1\n      - 0\n"), ==,
	                 clawt_test_count_substrings(out, "-back\n") +
	                 clawt_test_count_substrings(out, "-left\n") +
	                 clawt_test_count_substrings(out, "-right\n"));
	g_assert_cmpuint(clawt_test_count_substrings(out, "-back\n"), >, 0);
}

#ifdef CLAWT_HAVE_POPPLER
/* The colour used most, not the average: a navy tile with a cyan stripe is navy. */
static void
test_tile_color(void)
{
	cairo_surface_t *tile = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 32, 32);
	cairo_t *cr = cairo_create(tile);
	GByteArray *png = g_byte_array_new();
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GBytes) junk = g_bytes_new_static("nope", 4);
	g_autoptr(GError) error = NULL;
	guint32 rgb = 0;

	cairo_set_source_rgb(cr, 0x0b / 255.0, 0x10 / 255.0, 0x26 / 255.0);
	cairo_paint(cr);
	cairo_set_source_rgb(cr, 0x4c / 255.0, 0xc9 / 255.0, 0xf0 / 255.0);
	cairo_rectangle(cr, 0, 14, 32, 4);
	cairo_fill(cr);
	cairo_destroy(cr);
	cairo_surface_write_to_png_stream(tile, append_png, png);
	cairo_surface_destroy(tile);
	bytes = g_byte_array_free_to_bytes(png);

	g_assert_true(clawt_office_restyle_tile_color(bytes, &rgb, &error));
	g_assert_no_error(error);
	g_assert_cmphex(rgb, ==, 0x0b1026);
	g_assert_false(clawt_office_restyle_tile_color(junk, &rgb, &error));
	g_assert_nonnull(error);
}

/* A tile of `size` pixels: clear, a dark ring `ring` wide, then a fill. */
static GBytes *
object_tile(gint ring, gboolean clear, guint32 fill)
{
	cairo_surface_t *tile = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 32, 32);
	cairo_t *cr = cairo_create(tile);
	GByteArray *png = g_byte_array_new();

	if (!clear) {
		cairo_set_source_rgb(cr, 0.5, 0.5, 0.5);
		cairo_paint(cr);
	}
	cairo_set_source_rgb(cr, 0x14 / 255.0, 0x10 / 255.0, 0x18 / 255.0);
	cairo_rectangle(cr, 4, 4, 24, 24);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, ((fill >> 16) & 0xff) / 255.0, ((fill >> 8) & 0xff) / 255.0,
	                     (fill & 0xff) / 255.0);
	cairo_rectangle(cr, 4 + ring, 4 + ring, 24 - 2 * ring, 24 - 2 * ring);
	cairo_fill(cr);
	cairo_destroy(cr);
	cairo_surface_write_to_png_stream(tile, append_png, png);
	cairo_surface_destroy(tile);
	return g_byte_array_free_to_bytes(png);
}

/*
 * An object on a clear tile is mostly outline: the hd booths came out
 * the colour of their own ink.  Its colour is the most used one that is
 * not outline-dark; an opaque fill keeps the plain answer, dark or not.
 */
static void
test_tile_color_object(void)
{
	/* a 6-pixel ring is 384 dark pixels around a 144-pixel teal fill */
	g_autoptr(GBytes) object = object_tile(6, TRUE, 0x2aa198u);
	g_autoptr(GBytes) fill = object_tile(6, FALSE, 0x2aa198u);
	g_autoptr(GBytes) ink = object_tile(6, TRUE, 0x101010u);
	g_autoptr(GError) error = NULL;
	guint32 rgb = 0;

	g_assert_true(clawt_office_restyle_tile_color(object, &rgb, &error));
	g_assert_no_error(error);
	g_assert_cmphex(rgb, ==, 0x2aa198);
	/* opaque: grey (448) beats the ring (384) and the fill, as before */
	g_assert_true(clawt_office_restyle_tile_color(fill, &rgb, &error));
	g_assert_cmphex(rgb, ==, 0x808080);
	/* nothing lit at all: the ink is the answer rather than none */
	g_assert_true(clawt_office_restyle_tile_color(ink, &rgb, &error));
	g_assert_cmphex(rgb, ==, 0x141018);
}
#endif

/*
 * A restyle an agent asked for counts against that agent's daily caps:
 * restyles recorded no spend at all (VENTURE #775).
 */
static void
test_restyle_records_its_spend(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *decision = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *spend = NULL;
	gint64 deadline;
	gint64 got = 0;

	the_mock = g_object_new(mock_media_get_type(), NULL);
	setup(&fixture);
	if (!clawt_office_sheet_available()) {
		teardown(&fixture);
		g_clear_object(&the_mock);
		g_test_skip("no cairo: the tiles are refused up front");
		return;
	}

	decision = clawt_daemon_office_restyle_ask(fixture.daemon, "modern-office", "spent",
	                                           "spent style", TRUE, FALSE, "kudu",
	                                           &error);
	g_assert_no_error(error);
	g_assert_nonnull(decision);
	g_free(approve_and_wait(&fixture, decision, "spent"));

	state = clawt_config_agent_state_dir(fixture.daemon->config, "kudu");
	spend = clawt_media_spend_path(state);
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline) {
		got = 0;
		clawt_media_spend_since(spend, 0, 0, &got, NULL, NULL);
		if (got > 0)
			break;
		g_main_context_iteration(fixture.context, FALSE);
		g_usleep(1000);
	}
	g_assert_cmpint(got, >, 0);
	g_assert_cmpint(got % 10000, ==, 0);

	teardown(&fixture);
	g_clear_object(&the_mock);
}

/*
 * A restyle reads and writes only inside packs: a base whose map names its
 * tiles anywhere else is refused before a card is put to anybody.
 */
static void
test_restyle_tiles_stay_in_the_pack(
	void
){
	static const gchar *const files[] = { "office.yaml", "office.rlevel",
	                                      "tiles.png", NULL };
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) asked = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *map = shipped("map.tmj");
	g_autofree gchar *to = NULL;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *outside = NULL;
	guint i;

	the_mock = g_object_new(mock_media_get_type(), NULL);
	setup(&fixture);

	if (!clawt_office_sheet_available()) {
		g_test_skip("this build cannot cut tiles, and refuses every restyle");
		teardown(&fixture);
		g_clear_object(&the_mock);
		return;
	}

	base = g_build_filename(fixture.daemon->state_dir, "office", "worlds", "mine", NULL);
	g_assert_cmpint(g_mkdir_with_parents(base, 0700), ==, 0);
	for (i = 0; files[i] != NULL; i++) {
		g_autofree gchar *from = g_build_filename(CLAWT_TEST_FIXTURES, "..", "..", "data",
			"office", "worlds", "modern-office", files[i], NULL);
		g_autofree gchar *copy = g_build_filename(base, files[i], NULL);
		g_autofree gchar *data = NULL;
		gsize length = 0;

		if (g_file_get_contents(from, &data, &length, NULL))
			g_assert_true(g_file_set_contents(copy, data, (gssize)length, NULL));
	}
	parts = g_strsplit(map, "\"tiles.png\"", 2);
	g_assert_cmpuint(g_strv_length(parts), ==, 2);
	outside = g_strconcat(parts[0], "\"../tiles.png\"", parts[1], NULL);
	to = g_build_filename(base, "map.tmj", NULL);
	g_assert_true(g_file_set_contents(to, outside, -1, NULL));

	asked = restyle(&fixture, "mine", "neon", "neon signs", FALSE);
	g_assert_true(clawt_ipc_frame_is_error(asked));
	g_assert_nonnull(strstr(json_object_get_string_member(json_node_get_object(asked),
	                                                      "error"), "inside its pack"));

	/* nor through a link in the pack that leads out of it */
	{
		g_autofree gchar *away = g_build_filename(fixture.daemon->state_dir, "away.png",
		                                          NULL);
		g_autofree gchar *tiles = g_build_filename(base, "tiles.png", NULL);
		g_autoptr(JsonNode) linked = NULL;

		g_assert_true(g_file_set_contents(to, map, -1, NULL));
		g_assert_cmpint(g_rename(tiles, away), ==, 0);
		g_assert_cmpint(symlink(away, tiles), ==, 0);
		linked = restyle(&fixture, "mine", "neon", "neon signs", FALSE);
		g_assert_true(clawt_ipc_frame_is_error(linked));
		g_assert_nonnull(strstr(json_object_get_string_member(
			json_node_get_object(linked), "error"), "inside its pack"));
	}

	teardown(&fixture);
	g_clear_object(&the_mock);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/office-restyle/kinds", test_kinds);
	g_test_add_func("/office-restyle/kinds-island", test_kinds_island);
	g_test_add_func("/office-restyle/kinds-need-names", test_kinds_need_names);
	g_test_add_func("/office-restyle/level", test_level);
	g_test_add_func("/office-restyle/model-size", test_model_size);
	g_test_add_func("/office-restyle/fit-scale", test_fit_scale);
	g_test_add_func("/office-restyle/level-fits", test_level_fits);
	g_test_add_func("/office-restyle/level-colors", test_level_colors);
#ifdef CLAWT_HAVE_POPPLER
	g_test_add_func("/office-restyle/tile-color", test_tile_color);
	g_test_add_func("/office-restyle/tile-color-object", test_tile_color_object);
#endif
	g_test_add_func("/office-restyle/prompt", test_prompt);
	g_test_add_func("/office-restyle/cut", test_cut);
	g_test_add_func("/office-restyle/end-to-end", test_restyle);
	g_test_add_func("/office-restyle/records-its-spend",
	                test_restyle_records_its_spend);
	g_test_add_func("/office-restyle/refusals", test_refusals);
	g_test_add_func("/office-restyle/one-assembly-per-name",
	                test_one_assembly_per_name);
	g_test_add_func("/office-restyle/tiles-stay-in-the-pack",
	                test_restyle_tiles_stay_in_the_pack);

	return g_test_run();
}
