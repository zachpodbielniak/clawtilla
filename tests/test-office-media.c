/*
 * test-office-media.c - Office characters from PixelLab and Meshy
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The sheet layout is pure and tested directly.  The two roads run
 * through the daemon against one mock generator behind the
 * media_client_factory seam, which answers each step in the shapes
 * ai-glib's clients do (ids `<operation>:<...>`, named results), so no
 * network and no key are involved.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "office/clawt-office-pack.h"

#include <glib/gstdio.h>
#include <string.h>

/* 16x24 and 12x20 PNGs: frames of different sizes, so the cell is the largest. */
#define TALL "iVBORw0KGgoAAAANSUhEUgAAABAAAAAYCAYAAADzoH0MAAAAHklEQVR4nGP4z8DwnxLMMGrAqAGjBowaMGrAcDIAAGqt/R9owhblAAAAAElFTkSuQmCC"
#define SMALL "iVBORw0KGgoAAAANSUhEUgAAAAwAAAAUCAYAAAC58NwRAAAAGUlEQVR4nGP4z8DwnxTMMKphVMOohsGsAQBisd4wgmGwrwAAAABJRU5ErkJggg=="

static GBytes *
png(const gchar *b64)
{
	gsize length = 0;
	guchar *data = g_base64_decode(b64, &length);

	return g_bytes_new_take(data, length);
}

/* ── The sheet ───────────────────────────────────────────────────── */

static GPtrArray *
row_of(guint n, const gchar *b64)
{
	GPtrArray *row = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
	guint i;

	for (i = 0; i < n; i++)
		g_ptr_array_add(row, png(b64));
	return row;
}

static void
test_layout(void)
{
	g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_ptr_array_unref);
	g_autoptr(JsonObject) animations = NULL;

	g_ptr_array_add(rows, row_of(1, TALL));
	g_ptr_array_add(rows, row_of(4, SMALL));
	g_ptr_array_add(rows, row_of(0, SMALL));   /* a walk PixelLab left out */
	g_ptr_array_add(rows, row_of(2, SMALL));
	g_ptr_array_add(rows, row_of(2, SMALL));

	animations = clawt_office_sheet_walk_layout(rows, 8);
	g_assert_true(json_object_has_member(animations, "idle"));
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(animations, "idle"), "frames"), ==, 1);
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(animations, "walk_down"), "frames"), ==, 4);
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(animations, "walk_left"), "row"), ==, 3);
	/* an empty row is left out, so the renderer falls back to idle */
	g_assert_false(json_object_has_member(animations, "walk_up"));
}

static void
test_compose(void)
{
	g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_ptr_array_unref);
	g_autoptr(GBytes) sheet = NULL;
	g_autoptr(GError) error = NULL;
	guint fw = 0;
	guint fh = 0;

	g_ptr_array_add(rows, row_of(1, TALL));
	g_ptr_array_add(rows, row_of(3, SMALL));

	sheet = clawt_office_sheet_compose(rows, &fw, &fh, &error);
	if (!clawt_office_sheet_available()) {
		g_assert_null(sheet);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
		return;
	}

	g_assert_no_error(error);
	g_assert_nonnull(sheet);
	/* the cell is the largest frame; the sheet three cells by two */
	g_assert_cmpuint(fw, ==, 16);
	g_assert_cmpuint(fh, ==, 24);
	{
		g_autofree gchar *dir = g_dir_make_tmp("clawt-sheet-XXXXXX", NULL);
		g_autofree gchar *path = g_build_filename(dir, "s.png", NULL);
		guint w = 0;
		guint h = 0;

		g_assert_true(g_file_set_contents(path, g_bytes_get_data(sheet, NULL),
		                                  (gssize)g_bytes_get_size(sheet), NULL));
		g_assert_true(clawt_office_png_size(path, &w, &h));
		g_assert_cmpuint(w, ==, 48);
		g_assert_cmpuint(h, ==, 48);
		clawt_test_remove_tree(dir);
	}
}

/* ── A mock of both services ─────────────────────────────────────── */

typedef struct {
	GObject  parent_instance;
	GString *submitted;   /* each operation, space-separated */
	gchar   *rig_input;   /* what the rig was asked to rig */
	gchar   *rig_skeleton; /* and on which skeleton */
	gchar   *walk_for;    /* which character the walk was for */
	gchar   *walk_mode;   /* the walk's animation mode */
	gchar   *walk_template; /* and its template */
	GString *walks;       /* each walk call: `direction@group ` */
	guint    refuse_walk; /* the walk call refused, from 1; 0 for none */
	guint    walk_calls;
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
mock_media_finalize(GObject *object)
{
	MockMedia *self = (MockMedia *)object;

	g_string_free(self->submitted, TRUE);
	g_free(self->rig_input);
	g_free(self->rig_skeleton);
	g_free(self->walk_for);
	g_free(self->walk_mode);
	g_free(self->walk_template);
	g_string_free(self->walks, TRUE);
	G_OBJECT_CLASS(mock_media_parent_class)->finalize(object);
}

static void
mock_media_init(MockMedia *self)
{
	self->submitted = g_string_new(NULL);
	self->walks = g_string_new(NULL);
}

static void
mock_media_class_init(MockMediaClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = mock_media_finalize;
}

/* A string parameter of a request, read back from its JSON. */
static gchar *
param(AiMediaRequest *request, const gchar *name)
{
	g_autofree gchar *json = ai_media_request_to_json(request);
	g_autoptr(JsonNode) node = json_from_string(json, NULL);
	JsonObject *root = json_node_get_object(node);
	JsonObject *params = json_object_has_member(root, "params")
		? json_object_get_object_member(root, "params") : root;

	return json_object_has_member(params, name)
		? g_strdup(json_object_get_string_member(params, name)) : NULL;
}

static void
mock_submit_async(AiMediaGenerator *self, AiMediaRequest *request,
                  GCancellable *cancellable, GAsyncReadyCallback callback,
                  gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	MockMedia *mock = (MockMedia *)self;
	g_autofree gchar *operation = param(request, "operation");
	const gchar *id = "unknown:x";

	g_string_append_printf(mock->submitted, "%s ", operation);
	if (g_strcmp0(operation, "character-animate") == 0 &&
	    ++mock->walk_calls == mock->refuse_walk && mock->refuse_walk > 0) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
		                        "the plan ran out");
		return;
	}
	if (g_strcmp0(operation, "character-4") == 0)
		id = "character-4:char9:-:j1";
	else if (g_strcmp0(operation, "character-animate") == 0) {
		g_free(mock->walk_for);
		mock->walk_for = param(request, "character_id");
		/* the template animates every direction; a custom action only
		 * the south view, which is what the first live run got */
		g_free(mock->walk_mode);
		mock->walk_mode = param(request, "mode");
		g_free(mock->walk_template);
		mock->walk_template = param(request, "template_animation_id");
		/* one direction a call, the later ones joining the first's group:
		 * four at once is refused on plans that run one at a time */
		{
			g_autofree gchar *group = param(request, "animation_group_id");
			g_autofree gchar *json = ai_media_request_to_json(request);
			g_autoptr(JsonNode) node = json_from_string(json, NULL);
			JsonObject *root = json_node_get_object(node);
			JsonObject *params = json_object_has_member(root, "params")
				? json_object_get_object_member(root, "params") : root;
			JsonArray *directions = json_object_has_member(params, "directions")
				? json_object_get_array_member(params, "directions") : NULL;
			guint i;

			for (i = 0; directions != NULL && i < json_array_get_length(directions); i++)
				g_string_append_printf(mock->walks, "%s%s",
				                       i > 0 ? "+" : "",
				                       json_array_get_string_element(directions, i));
			g_string_append_printf(mock->walks, "@%s ", group != NULL ? group : "-");
		}
		id = "character-animate:char9:g1:j2";
	} else if (g_strcmp0(operation, "image-to-3d") == 0 ||
	           g_strcmp0(operation, "text-to-3d") == 0)
		/* ai-glib 0.24+: one task, `<operation>:<task>` (API v2) */
		id = "text-to-3d:task5";
	else if (g_strcmp0(operation, "rig") == 0) {
		g_free(mock->rig_input);
		mock->rig_input = param(request, "input_task_id");
		g_free(mock->rig_skeleton);
		mock->rig_skeleton = param(request, "skeleton_template");
		id = "rig:task6";
	}
	g_task_return_pointer(task, g_strdup(id), g_free);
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

	if (g_str_has_prefix(job_id, "character-4:")) {
		ai_media_job_add_named_result(job, "south", "data:image/png;base64," TALL);
		ai_media_job_add_named_result(job, "north", "data:image/png;base64," TALL);
	} else if (g_str_has_prefix(job_id, "character-animate:")) {
		ai_media_job_add_named_result(job, "south:0", "data:image/png;base64," SMALL);
		ai_media_job_add_named_result(job, "south:1", "data:image/png;base64," SMALL);
		ai_media_job_add_named_result(job, "north:0", "data:image/png;base64," SMALL);
		ai_media_job_add_named_result(job, "west:0", "data:image/png;base64," SMALL);
		ai_media_job_add_named_result(job, "east:0", "data:image/png;base64," SMALL);
		/* not a direction the sheet draws: never fetched */
		ai_media_job_add_named_result(job, "spritesheet", "http://plain.invalid/s.zip");
		ai_media_job_set_cost_micro_usd(job, 30000);
	} else if (g_str_has_prefix(job_id, "rig:")) {
		/* "glTF" and padding: enough to be a .glb on disk */
		ai_media_job_add_named_result(job, "anim:walking",
		                              "data:model/gltf-binary;base64,Z2xURgIAAAA=");
		ai_media_job_set_credits(job, 5);
	} else {
		ai_media_job_set_credits(job, 20);
	}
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
setup(Fixture *fixture, const gchar *office)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-office-media-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"office:\n  enabled: true\n%s"
		"  world_dirs: [\"%s/../../data/office/worlds\"]\n"
		"agents:\n"
		"  - id: kudu\n    description: finds deals\n"
		"    runtime:\n      autostart: false\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, office, CLAWT_TEST_FIXTURES);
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

/* The open media card, once posted. */
static ClawtDecision *
media_card(Fixture *fixture)
{
	g_autoptr(GPtrArray) open = clawt_decision_store_list(fixture->daemon->decisions,
	                                                      TRUE);
	guint i;

	for (i = 0; i < open->len; i++) {
		ClawtDecision *d = g_ptr_array_index(open, i);

		if (g_str_has_prefix(clawt_decision_get_id(d), "office-generate-media-"))
			return clawt_decision_copy(d);
	}
	return NULL;
}

static void
approve(Fixture *fixture, ClawtDecision *decision)
{
	g_autoptr(JsonNode) frame = clawt_ipc_request_new("decision.answer", "a1");
	g_autoptr(JsonNode) reply = NULL;

	clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(
		"decision", clawt_decision_get_id(decision), "answer", "approve", NULL));
	reply = clawt_daemon_handle_request(fixture->daemon, frame);
	g_assert_false(clawt_ipc_frame_is_error(reply));
}

/* kudu's character, once @done says it is made, iterating with a watchdog. */
static ClawtOfficeCharacter *
wait_for_character(Fixture *fixture, gboolean (*done)(ClawtOfficeCharacter *))
{
	g_autofree gchar *chars = clawt_daemon_office_characters_dir(fixture->daemon);
	g_autofree gchar *kudu = g_build_filename(chars, "kudu", NULL);
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	ClawtOfficeCharacter *made = NULL;

	while (g_get_monotonic_time() < deadline) {
		g_clear_pointer(&made, clawt_office_character_free);
		made = clawt_office_character_load(kudu, NULL);
		if (made != NULL && done(made))
			return made;
		g_main_context_iteration(fixture->context, FALSE);
	}
	return made;
}

/*
 * The road ends on the daemon's context after the import, which runs on
 * a pool thread (VENTURE #416): the files can be on disk a moment before
 * the spend is recorded.  Waits for the spend to reach @micros.
 */
static gint64
wait_for_spend(Fixture *fixture, gint64 micros)
{
	g_autofree gchar *state = clawt_config_agent_state_dir(fixture->daemon->config,
	                                                       "kudu");
	g_autofree gchar *spend = clawt_media_spend_path(state);
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	gint64 got = 0;

	while (g_get_monotonic_time() < deadline) {
		got = 0;
		clawt_media_spend_since(spend, 0, 0, &got, NULL, NULL);
		if (got >= micros)
			break;
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(1000);
	}
	return got;
}

/* The row called @name, or NULL. */
static ClawtOfficeAnimation *
animation(ClawtOfficeCharacter *made, const gchar *name)
{
	guint i;

	for (i = 0; made->animations != NULL && i < made->animations->len; i++) {
		ClawtOfficeAnimation *one = g_ptr_array_index(made->animations, i);

		if (g_strcmp0(one->name, name) == 0)
			return one;
	}
	return NULL;
}

static gboolean
has_sheet(ClawtOfficeCharacter *made)
{
	return made->sheet != NULL;
}

static gboolean
has_both(ClawtOfficeCharacter *made)
{
	return made->sheet != NULL && made->mesh != NULL;
}

/*
 * PixelLab: asked once, nothing before the yes; then a character, its
 * walk for that character, and a sheet with a row per direction.
 */
static void
test_pixellab_road(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtDecision) card = NULL;
	g_autoptr(ClawtOfficeCharacter) made = NULL;
	g_autofree gchar *service = NULL;

	the_mock = g_object_new(mock_media_get_type(), NULL);
	setup(&fixture, "  asset_api: pixellab\n  pixel_size: 32\n");

	g_assert_true(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", &service,
	                                               &error));
	g_assert_no_error(error);
	g_assert_cmpstr(service, ==, "pixellab");
	card = media_card(&fixture);
	g_assert_nonnull(card);
	g_assert_nonnull(strstr(clawt_decision_get_question(card), "32x32 character"));
	g_assert_cmpuint(the_mock->submitted->len, ==, 0);

	approve(&fixture, card);
	made = wait_for_character(&fixture, has_sheet);
	g_assert_nonnull(made);
	g_assert_cmpstr(made->sheet, ==, "generated/sheet.png");
	g_assert_cmpstr(the_mock->submitted->str, ==,
	                "character-4 character-animate character-animate "
	                "character-animate character-animate ");
	g_assert_cmpstr(the_mock->walks->str, ==,
	                "south@- north@g1 west@g1 east@g1 ");
	g_assert_cmpstr(the_mock->walk_for, ==, "char9");
	g_assert_cmpstr(the_mock->walk_mode, ==, "template");
	g_assert_cmpstr(the_mock->walk_template, ==, "walking");

	if (clawt_office_sheet_available()) {
		/* the cell is the tallest frame; the walk has a row per direction */
		g_assert_cmpuint(made->frame_width, ==, 16);
		g_assert_cmpuint(made->frame_height, ==, 24);
		g_assert_nonnull(animation(made, "walk_down"));
		g_assert_cmpuint(animation(made, "walk_down")->frames, ==, 2);
		g_assert_nonnull(animation(made, "walk_right"));
	} else {
		g_assert_null(animation(made, "walk_down"));
	}

	/* what it cost is where the daily caps read it */
	/* every walk call is billed, not only the last: four at $0.03 */
	g_assert_cmpint(wait_for_spend(&fixture, 4 * 30000), ==, 4 * 30000);

	teardown(&fixture);
	g_clear_object(&the_mock);
}

/*
 * PixelLab for the 2D view and Meshy for the 3D one: one card, both
 * roads, the rig given the model's newest task, the walking GLB attached.
 */
static void
test_both_roads(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtDecision) card = NULL;
	g_autoptr(ClawtOfficeCharacter) made = NULL;

	the_mock = g_object_new(mock_media_get_type(), NULL);
	setup(&fixture, "  asset_api: pixellab\n  asset_api_3d: meshy\n");

	g_assert_true(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL, &error));
	card = media_card(&fixture);
	g_assert_nonnull(card);
	g_assert_nonnull(strstr(clawt_decision_get_question(card), "PixelLab"));
	g_assert_nonnull(strstr(clawt_decision_get_question(card), "Meshy: a 3D model"));
	g_assert_nonnull(strstr(clawt_decision_get_question(card), "credits"));

	approve(&fixture, card);
	made = wait_for_character(&fixture, has_both);
	g_assert_nonnull(made);
	g_assert_cmpstr(made->mesh, ==, "generated/model.glb");
	g_assert_cmpstr(the_mock->rig_input, ==, "task5");
	/*
	 * VENTURE #915: Meshy's API v2 rigs on the mixamo skeleton unless
	 * told otherwise; the office's scene and every character made so far
	 * use Meshy's own (v1's), so the rig asks for it.
	 */
	g_assert_cmpstr(the_mock->rig_skeleton, ==, "meshyrig");
	/* both roads ended, back on the daemon's context, before the stop */
	g_assert_cmpint(wait_for_spend(&fixture, 1), >, 0);

	teardown(&fixture);
	g_clear_object(&the_mock);
}

/*
 * VENTURE #416: the finished character's import -- a temporary file, the
 * copy into the character, its manifest -- ran on the daemon's context.
 * It runs on a pool thread now: slowed to 400 ms there, a 50 ms tick
 * keeps firing until the sheet is on disk.
 */
static gboolean
note_gap(gpointer data)
{
	gint64 *last_and_gap = data;
	gint64 now = g_get_monotonic_time();

	if (now - last_and_gap[0] > last_and_gap[1])
		last_and_gap[1] = now - last_and_gap[0];
	last_and_gap[0] = now;
	return G_SOURCE_CONTINUE;
}

/*
 * clawt-test: serial /office-media/import-off-the-loop
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_import_is_off_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtDecision) card = NULL;
	g_autoptr(ClawtOfficeCharacter) made = NULL;
	gint64 last_and_gap[2] = { 0, 0 };
	GSource *tick;

	the_mock = g_object_new(mock_media_get_type(), NULL);
	setup(&fixture, "  asset_api: pixellab\n  pixel_size: 32\n");
	g_assert_true(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL,
	                                               &error));
	g_assert_no_error(error);
	card = media_card(&fixture);
	g_assert_nonnull(card);

	clawt_daemon_office_media_set_import_delay(400);
	tick = g_timeout_source_new(50);
	g_source_set_callback(tick, note_gap, last_and_gap, NULL);
	g_source_attach(tick, fixture.context);
	/* counted from here: a stall before the first tick is a gap too */
	last_and_gap[0] = g_get_monotonic_time();

	approve(&fixture, card);
	made = wait_for_character(&fixture, has_sheet);
	g_assert_nonnull(made);
	g_assert_cmpint(wait_for_spend(&fixture, 4 * 30000), ==, 4 * 30000);

	g_source_destroy(tick);
	g_source_unref(tick);
	clawt_daemon_office_media_set_import_delay(0);

	g_test_message("longest gap %" G_GINT64_FORMAT " us", last_and_gap[1]);
	g_assert_cmpint(last_and_gap[1], <, 3 * 50 * 1000);

	teardown(&fixture);
	g_clear_object(&the_mock);
}

/* With no key at all, the request is refused where the person reads it. */
static void
test_no_key(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;

	the_mock = NULL;
	setup(&fixture, "  asset_api: pixellab\n");
	fixture.daemon->media_client_factory = NULL;

	g_assert_false(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL,
	                                                &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "office api-key pixellab"));
	g_assert_null(media_card(&fixture));

	teardown(&fixture);
}

/* A road that fails is warned about; counted, not fatal, here. */
static void
count_road_warnings(const gchar *domain, GLogLevelFlags level,
                    const gchar *message, gpointer data)
{
	(void)domain;
	(void)level;
	if (strstr(message, "office character was not made") != NULL)
		(*(guint *)data)++;
}

/*
 * A road that fails part-way was billed for the jobs it ran, and only a
 * whole road recorded its spend: the daily caps never saw it, and a
 * retry paid again (VENTURE #775).  The third walk is refused here,
 * after two at $0.03 each.
 */
static void
test_a_failed_road_records_its_spend(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtDecision) card = NULL;
	GLogLevelFlags was_fatal;
	guint handler;
	guint warned = 0;

	the_mock = g_object_new(mock_media_get_type(), NULL);
	the_mock->refuse_walk = 3;
	setup(&fixture, "  asset_api: pixellab\n  pixel_size: 32\n");
	g_assert_true(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL,
	                                               &error));
	g_assert_no_error(error);
	card = media_card(&fixture);
	g_assert_nonnull(card);

	was_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL,
	                            count_road_warnings, &warned);
	approve(&fixture, card);
	g_assert_cmpint(wait_for_spend(&fixture, 2 * 30000), ==, 2 * 30000);
	g_log_remove_handler("Clawtilla", handler);
	g_log_set_always_fatal(was_fatal);
	g_assert_cmpuint(warned, ==, 1);

	teardown(&fixture);
	g_clear_object(&the_mock);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/office-media/layout", test_layout);
	g_test_add_func("/office-media/compose", test_compose);
	g_test_add_func("/office-media/pixellab", test_pixellab_road);
	g_test_add_func("/office-media/both", test_both_roads);
	g_test_add_func("/office-media/no-key", test_no_key);
	g_test_add_func("/office-media/failed-road-records-its-spend",
	                test_a_failed_road_records_its_spend);
	g_test_add_func("/office-media/import-off-the-loop",
	                test_import_is_off_the_loop);

	return g_test_run();
}
