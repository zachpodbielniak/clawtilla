/*
 * test-media-tools.c - Meshy and PixelLab for agents
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The pure half (clawt-media.c: requests, prices, file names, spend) is
 * tested directly.  The daemon half is driven through the tools with a
 * mock generator behind the media_client_factory seam, as the office's
 * tests do: no network, no service, no key.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"
#include "clawt-http.h"

#include <dlfcn.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

/*
 * A slow disk for one file name: rename(2) onto a path ending in
 * @slow_name sleeps first.  Every atomic write ends in that rename, so a
 * write made on the loop holds it for the delay.
 */
static gchar *slow_name;
static gint slow_ms;
static gint slowed;

int
rename(const char *from, const char *to)
{
	static int (*real_rename)(const char *, const char *) = NULL;
	gint delay = g_atomic_int_get(&slow_ms);

	if (real_rename == NULL)
		real_rename = (int (*)(const char *, const char *))
			dlsym(RTLD_NEXT, "rename");
	if (delay > 0 && to != NULL && slow_name != NULL &&
	    g_str_has_suffix(to, slow_name)) {
		g_atomic_int_inc(&slowed);
		g_usleep((gulong)delay * 1000);
	}
	return real_rename(from, to);
}

/* clawt_beneath_write() ends in this one, by the name inside a directory. */
int
renameat(int from_dir, const char *from, int to_dir, const char *to)
{
	static int (*real_renameat)(int, const char *, int, const char *) = NULL;
	gint delay = g_atomic_int_get(&slow_ms);

	if (real_renameat == NULL)
		real_renameat = (int (*)(int, const char *, int, const char *))
			dlsym(RTLD_NEXT, "renameat");
	if (delay > 0 && slow_name != NULL &&
	    g_strcmp0(to, slow_name + 1) == 0) {
		g_atomic_int_inc(&slowed);
		g_usleep((gulong)delay * 1000);
	}
	return real_renameat(from_dir, from, to_dir, to);
}

/* A 1x1 PNG, as PixelLab answers a picture: inline, as a data URL. */
#define PNG_B64 "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg=="

/* ── The pure half ───────────────────────────────────────────────── */

static JsonObject *
object_from(
	const gchar *json
){
	g_autoptr(JsonNode) node = json_from_string(json, NULL);

	g_assert_nonnull(node);
	return json_object_ref(json_node_get_object(node));
}

static void
test_service_for_tool(void)
{
	g_assert_cmpstr(clawt_media_service_for_tool("clawtilla_meshy_job"), ==, "meshy");
	g_assert_cmpstr(clawt_media_service_for_tool("clawtilla_pixellab_generate"), ==,
	                "pixellab");
	g_assert_null(clawt_media_service_for_tool("clawtilla_web_search"));
	g_assert_null(clawt_media_service_for_tool(NULL));
}

static void
test_request(void)
{
	g_autoptr(JsonObject) args = object_from(
		"{\"operation\":\"image\",\"prompt\":\"a red desk\","
		"\"params\":{\"image_size\":{\"width\":32,\"height\":32},"
		"\"operation\":\"sneaky\"}}");
	g_autoptr(JsonObject) none = object_from("{\"prompt\":\"x\"}");
	g_autoptr(AiMediaRequest) request = NULL;
	g_autoptr(GError) error = NULL;

	request = clawt_media_request_new("pixellab", args, &error);
	g_assert_no_error(error);
	g_assert_true(ai_media_request_has_param(request, "image_size"));
	g_assert_cmpstr(ai_media_request_get_prompt(request), ==, "a red desk");

	/* the operation is said once, by its own argument */
	{
		g_autofree gchar *json = ai_media_request_to_json(request);

		g_assert_null(strstr(json, "sneaky"));
	}

	g_assert_null(clawt_media_request_new("meshy", none, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
}

static void
test_cost_line(void)
{
	g_autoptr(JsonObject) meshy = object_from(
		"{\"operation\":\"rig\"}");
	g_autoptr(JsonObject) pixel = object_from(
		"{\"operation\":\"character-4\"}");
	g_autofree gchar *m = clawt_media_cost_line("meshy", meshy);
	g_autofree gchar *p = clawt_media_cost_line("pixellab", pixel);

	g_assert_cmpstr(m, ==, "Meshy rig: about 5 credits, from Meshy's price list.");
	g_assert_nonnull(strstr(p, "priced by PixelLab when it is done"));
	g_assert_nonnull(strstr(p, CLAWT_MEDIA_PIXELLAB_TYPICAL));
}

static void
test_file_names(void)
{
	g_autofree gchar *a = clawt_media_file_name("south:0", "data:image/png;base64,AA");
	g_autofree gchar *b = clawt_media_file_name("glb", "https://x.invalid/a?b=1");
	g_autofree gchar *c = clawt_media_file_name("rig:fbx", NULL);
	g_autofree gchar *d = clawt_media_file_name("../../etc/passwd",
	                                            "https://x.invalid/t.png");
	g_autofree gchar *e = clawt_media_file_name("thumb",
	                                            "https://x.invalid/a/thumb.PNG");

	g_assert_cmpstr(a, ==, "south-0.png");
	g_assert_cmpstr(b, ==, "glb.glb");
	g_assert_cmpstr(c, ==, "rig-fbx.fbx");
	g_assert_null(strchr(d, '/'));
	g_assert_true(d[0] != '.');
	g_assert_cmpstr(e, ==, "thumb.png");

	g_assert_cmpuint(clawt_media_max_bytes_for(b), ==, CLAWT_MEDIA_MAX_MODEL_BYTES);
	g_assert_cmpuint(clawt_media_max_bytes_for(a), ==, CLAWT_MEDIA_MAX_IMAGE_BYTES);
}

static void
test_spend(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-media-XXXXXX", NULL);
	g_autofree gchar *path = clawt_media_spend_path(dir);
	g_autoptr(GError) error = NULL;
	gint64 micros = -1, unpriced = -1, calls = -1;

	/* missing is zero */
	clawt_media_spend_since(path, 0, 0, &micros, &unpriced, &calls);
	g_assert_cmpint(micros, ==, 0);
	g_assert_cmpint(calls, ==, 0);

	g_assert_true(clawt_media_spend_record(path, "pixellab", "image", "j1",
	                                       40000, -1, &error));
	g_assert_true(clawt_media_spend_record(path, "meshy", "rig", "j2",
	                                       -1, 5, &error));
	g_assert_no_error(error);

	/* credits unpriced without a price, converted with one */
	clawt_media_spend_since(path, 0, 0, &micros, &unpriced, &calls);
	g_assert_cmpint(micros, ==, 40000);
	g_assert_cmpint(unpriced, ==, 5);
	g_assert_cmpint(calls, ==, 2);

	clawt_media_spend_since(path, 0, 20000, &micros, &unpriced, NULL);
	g_assert_cmpint(micros, ==, 140000);
	g_assert_cmpint(unpriced, ==, 0);

	/* a later window sees nothing */
	clawt_media_spend_since(path, G_MAXINT64 / 2, 0, &micros, NULL, &calls);
	g_assert_cmpint(calls, ==, 0);

	clawt_test_remove_tree(dir);
}

/* ── A mock service ──────────────────────────────────────────────── */

typedef struct {
	GObject  parent_instance;
	guint    submits;
	gchar   *last_operation;
	gchar   *last_polled;
	GString *downloads;   /* every non-data: URL the client was asked for */
} MockMedia;

/* the API base the mock says it has, as a real client's `base-url` */
#define MOCK_BASE "https://api.test.invalid/v2"

/*
 * What the keyed-fetch tests point the mock at: its base URL (a loopback
 * one, served on a unix socket) and the sprite sheet an object-8 job
 * answers with.  NULL for every other test, which then never fetches a
 * sheet from anywhere.
 */
static gchar *mock_base;
static gchar *mock_sheet;

/* the key the fixture's pixellab integration names (token: {env: ...}) */
#define TEST_PIXELLAB_TOKEN "pl-test-token-915-do-not-log"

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
	g_free(((MockMedia *)object)->last_operation);
	g_free(((MockMedia *)object)->last_polled);
	g_string_free(((MockMedia *)object)->downloads, TRUE);
	G_OBJECT_CLASS(mock_media_parent_class)->finalize(object);
}

static void
mock_media_init(MockMedia *self)
{
	self->downloads = g_string_new(NULL);
}

static void
mock_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	(void)object;
	(void)pspec;
	if (id == 1)
		g_value_set_string(value, mock_base != NULL ? mock_base : MOCK_BASE);
}

static void
mock_media_class_init(MockMediaClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = mock_media_finalize;
	object_class->get_property = mock_get_property;
	g_object_class_install_property(object_class, 1,
		g_param_spec_string("base-url", NULL, NULL, MOCK_BASE,
		                    G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
}

/* The operation a request names, read back from its JSON. */
static gchar *
operation_of(AiMediaRequest *request)
{
	g_autofree gchar *json = ai_media_request_to_json(request);
	g_autoptr(JsonNode) node = json_from_string(json, NULL);
	JsonObject *root = json_node_get_object(node);
	JsonObject *params = json_object_has_member(root, "params")
		? json_object_get_object_member(root, "params") : root;

	return g_strdup(json_object_get_string_member_with_default(params,
	                                                           "operation", ""));
}

static void
mock_submit_async(AiMediaGenerator *self, AiMediaRequest *request,
                  GCancellable *cancellable, GAsyncReadyCallback callback,
                  gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	g_autofree gchar *json = ai_media_request_to_json(request);
	MockMedia *mock = (MockMedia *)self;

	g_autofree gchar *operation = operation_of(request);
	const gchar *id = "job-7";

	mock->submits++;
	g_free(mock->last_operation);
	mock->last_operation = g_strdup(json);

	/* each operation's id in ai-glib's own shape */
	if (g_strcmp0(operation, "text-to-3d") == 0)
		id = "text-to-3d:p1";
	else if (g_strcmp0(operation, "rig-check") == 0)
		id = "rig-check:t9";
	else if (g_strcmp0(operation, "print-analyze") == 0)
		id = "print-analyze:t8";
	else if (g_strcmp0(operation, "object-1") == 0)
		id = "object-1:ob-pack:-:bg-a1";
	else if (g_strcmp0(operation, "object-expand") == 0)
		id = "object-expand:ob-1:-:bg-a2";
	else if (g_strcmp0(operation, "object-8") == 0)
		id = "object-8:ob-8:-:bg-a3";
	else if (g_strcmp0(operation, "object-dismiss") == 0)
		id = "sync:dismissed";
	else if (g_strcmp0(operation, "music-style") == 0)
		id = "sync:style";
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
	MockMedia *mock = (MockMedia *)self;
	/* a Meshy text-to-3d job takes a new id once its refine starts */
	AiMediaJob *job = ai_media_job_new(g_str_has_prefix(job_id, "text-to-3d:")
	                                   ? "text-to-3d:p1:r2" : job_id,
	                                   AI_MEDIA_JOB_STATE_DONE);

	g_free(mock->last_polled);
	mock->last_polled = g_strdup(job_id);

	/*
	 * What ai-glib 0.25 answers for each kind of job: an answer that is
	 * not a file, a review waiting for a choice, a text result, a sheet
	 * behind the key, and nothing at all.
	 */
	if (g_str_has_prefix(job_id, "rig-check:") ||
	    g_str_has_prefix(job_id, "print-analyze:")) {
		g_autoptr(JsonNode) output = json_from_string(
			g_str_has_prefix(job_id, "rig-check:")
			? "{\"riggable\": false, \"reasons\": [\"not a humanoid\"]}"
			: "{\"printability\": {\"status\": \"healthy\", "
			  "\"issue_count\": 0}}", NULL);

		ai_media_job_set_output(job, output);
		ai_media_job_set_credits(job, 1);
	} else if (g_str_has_prefix(job_id, "object-1:")) {
		ai_media_job_set_provider_status(job, "review");
		ai_media_job_add_named_result(job, "candidate:0",
		                              "data:image/png;base64," PNG_B64);
		ai_media_job_add_named_result(job, "candidate:1",
		                              "data:image/png;base64," PNG_B64);
	} else if (g_str_has_prefix(job_id, "object-expand:")) {
		ai_media_job_set_provider_status(job, "review-expansion");
		ai_media_job_add_named_result(job, "east",
		                              "data:image/png;base64," PNG_B64);
	} else if (g_str_has_prefix(job_id, "object-8:")) {
		ai_media_job_set_provider_status(job, "completed");
		ai_media_job_add_named_result(job, "south",
		                              "data:image/png;base64," PNG_B64);
		if (mock_sheet != NULL) {
			g_autofree gchar *public_sheet = g_strconcat(mock_base,
				"/characters/c1/spritesheet", NULL);

			ai_media_job_add_named_result(job, "spritesheet", mock_sheet);
			/* not the keyed shape: never sent the key, never fetched over http */
			ai_media_job_add_named_result(job, "other", public_sheet);
		}
	} else if (g_strcmp0(job_id, "sync:style") == 0) {
		g_autoptr(JsonNode) output = json_from_string(
			"{\"style\": \"slow marimba\"}", NULL);

		/* "slow marimba" */
		ai_media_job_add_named_result(job, "style",
		                              "data:text/plain;base64,c2xvdyBtYXJpbWJh");
		ai_media_job_set_output(job, output);
	} else if (g_strcmp0(job_id, "sync:dismissed") == 0) {
		/* PixelLab answers a dismissal with nothing to keep */
	} else {
		ai_media_job_add_named_result(job, "image",
		                              "data:image/png;base64," PNG_B64);
		ai_media_job_add_named_result(job, "elsewhere", "http://plain.invalid/x.png");
		ai_media_job_set_cost_micro_usd(job, 40000);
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
	guchar *data;

	/* a real client sends its key for the one URL that needs it */
	if (!g_str_has_prefix(url, "data:")) {
		g_string_append_printf(((MockMedia *)self)->downloads, "%s ", url);
		g_task_return_pointer(task, g_bytes_new_static("PK\x03\x04", 4),
		                      (GDestroyNotify)g_bytes_unref);
		return;
	}

	data = g_base64_decode(comma != NULL ? comma + 1 : "", &length);
	g_task_return_pointer(task, g_bytes_new_take(data, length),
	                      (GDestroyNotify)g_bytes_unref);
}

static GBytes *
mock_download_finish(AiMediaGenerator *self, GAsyncResult *result,
                     GError **error)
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
	return g_object_ref(AI_MEDIA_GENERATOR(the_mock));
}

/* ── The daemon ──────────────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
} Fixture;

/*
 * A daemon over a fresh directory; @jobs, when given, is a
 * `<state_dir>/media/jobs.json` left by an earlier daemon.
 */
static void
setup_with_jobs(Fixture *fixture, const gchar *rules, const gchar *jobs)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-media-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"  exchange_dir: \"%s/exchange\"\n"
		"integrations:\n"
		"  - name: pl\n    type: pixellab\n    scope: selected\n"
		"    agents: [alpha]\n    token: {env: CLAWT_TEST_PIXELLAB}\n"
		"  - name: me\n    type: meshy\n    scope: selected\n"
		"    agents: [alpha]\n    token: {env: CLAWT_TEST_MESHY}\n"
		"agents:\n"
		"  - id: alpha\n    computer:\n      type: none\n"
		"    runtime:\n      autostart: false\n%s"
		"  - id: beta\n    computer:\n      type: none\n"
		"    runtime:\n      autostart: false\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, fixture->dir, rules);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));

	if (jobs != NULL) {
		g_autofree gchar *media = g_build_filename(fixture->dir, "state",
		                                           "media", NULL);
		g_autofree gchar *file = g_build_filename(media, "jobs.json", NULL);

		g_assert_cmpint(g_mkdir_with_parents(media, 0700), ==, 0);
		g_assert_true(g_file_set_contents(file, jobs, -1, &error));
	}

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));

	the_mock = g_object_new(mock_media_get_type(), NULL);
	fixture->daemon->media_client_factory = mock_factory;
}

static void
setup(Fixture *fixture, const gchar *rules)
{
	setup_with_jobs(fixture, rules, NULL);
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
	g_clear_object(&the_mock);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

static JsonNode *
tools_call(const gchar *tool, const gchar *arguments)
{
	g_autofree gchar *json = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);

	return json_from_string(json, NULL);
}

typedef struct {
	JsonNode *response;
	gboolean  done;
} Waiter;

static void
on_called(GObject *source, GAsyncResult *result, gpointer data)
{
	Waiter *waiter = data;

	waiter->response = clawt_mcp_tools_call_finish(CLAWT_MCP_TOOLS(source),
	                                               result);
	waiter->done = TRUE;
}

static gboolean
on_watchdog(gpointer data)
{
	(void)data;
	g_error("the media call did not answer");
	return G_SOURCE_REMOVE;
}

/* A call on the deferred path, waited for with a watchdog. */
static JsonNode *
call_async(Fixture *fixture, const gchar *agent, const gchar *tool,
           const gchar *arguments)
{
	g_autoptr(JsonNode) request = tools_call(tool, arguments);
	Waiter waiter = { NULL, FALSE };
	GSource *watchdog = g_timeout_source_new_seconds(20);

	g_source_set_callback(watchdog, on_watchdog, NULL, NULL);
	g_source_attach(watchdog, fixture->context);

	g_assert_true(clawt_mcp_tools_call_defers(fixture->daemon->mcp_tools,
	                                          agent, request));
	g_main_context_push_thread_default(fixture->context);
	clawt_mcp_tools_call_async(fixture->daemon->mcp_tools, agent, NULL,
	                           request, on_called, &waiter);
	while (!waiter.done)
		g_main_context_iteration(fixture->context, TRUE);
	g_main_context_pop_thread_default(fixture->context);

	g_source_destroy(watchdog);
	g_source_unref(watchdog);
	return waiter.response;
}

/* The text of a tool response, joined. */
static gchar *
response_text(JsonNode *response)
{
	JsonObject *result = json_object_get_object_member(
		json_node_get_object(response), "result");
	JsonArray *content = json_object_get_array_member(result, "content");
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < json_array_get_length(content); i++) {
		JsonObject *item = json_array_get_object_element(content, i);

		if (g_strcmp0(json_object_get_string_member(item, "type"), "text") == 0)
			g_string_append(out, json_object_get_string_member(item, "text"));
	}
	return g_string_free(out, FALSE);
}

static gboolean
offered(Fixture *fixture, const gchar *agent, const gchar *tool)
{
	return clawt_mcp_tools_is_permitted(fixture->daemon->mcp_tools, agent, tool);
}

/* Only the agent the service is bound to is offered its tools. */
static void
test_gate(void)
{
	Fixture fixture = { 0 };

	setup(&fixture, "");
	g_assert_true(offered(&fixture, "alpha", "clawtilla_pixellab_generate"));
	g_assert_true(offered(&fixture, "alpha", "clawtilla_pixellab_job"));
	g_assert_false(offered(&fixture, "beta", "clawtilla_pixellab_generate"));
	g_assert_true(offered(&fixture, "alpha", "clawtilla_meshy_generate"));
	g_assert_false(offered(&fixture, "beta", "clawtilla_meshy_balance"));
	teardown(&fixture);
}

/*
 * With no rule, a generation is asked of a person: the route that cannot
 * wait refuses it saying so, and the deferred route would ask.
 */
static void
test_asks_by_default(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) request = tools_call("clawtilla_pixellab_generate",
		"{\"operation\":\"image\",\"prompt\":\"a desk\"}");
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;

	setup(&fixture, "");
	response = clawt_mcp_tools_call(fixture.daemon->mcp_tools, "alpha", NULL,
	                                request);
	text = response_text(response);
	g_assert_nonnull(strstr(text, "a paid service"));
	g_assert_cmpuint(the_mock->submits, ==, 0);

	/* a read is not asked */
	g_assert_false(clawt_mcp_tools_call_defers(fixture.daemon->mcp_tools,
		"beta", request));
	teardown(&fixture);
}

/*
 * A paid call is held until the operator answers, and the agent is told
 * so in the listing it reads: the first live run's agent gave up on a
 * held call after four minutes, ending its turn, which withdrew the ask.
 */
static void
test_paid_tools_say_they_wait(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) listing = NULL;
	JsonArray *tools;
	guint paid = 0;
	guint i;

	setup(&fixture, "");
	listing = clawt_mcp_tools_list(fixture.daemon->mcp_tools, "alpha");
	tools = json_object_get_array_member(json_node_get_object(listing), "tools");
	for (i = 0; i < json_array_get_length(tools); i++) {
		JsonObject *tool = json_array_get_object_element(tools, i);
		const gchar *name = json_object_get_string_member(tool, "name");
		const gchar *description = json_object_get_string_member(tool, "description");

		if (!g_str_has_suffix(name, "_generate"))
			continue;
		paid++;
		g_assert_nonnull(strstr(description, "ending the turn withdraws the request"));
	}
	/* alpha holds both services */
	g_assert_cmpuint(paid, ==, 2);
	teardown(&fixture);
}

/*
 * Allowed by a rule: the call goes to the service, the result is saved
 * beside a provenance.yaml where the agent can read it, a non-https link
 * is refused rather than fetched, and what it cost is recorded where the
 * daily caps read it.
 */
static void
test_generate_saves(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *spend = NULL;
	g_autofree gchar *saved = NULL;
	g_autofree gchar *image = NULL;
	g_autofree gchar *provenance = NULL;
	gint64 micros = 0;
	const gchar *at;
	gchar *line_end;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");
	response = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                      "{\"operation\":\"image\",\"prompt\":\"a desk\"}");
	text = response_text(response);

	g_assert_cmpuint(the_mock->submits, ==, 1);
	g_assert_nonnull(strstr(the_mock->last_operation, "\"image\""));
	g_assert_nonnull(strstr(text, "is done, costing $0.0400"));
	g_assert_nonnull(strstr(text, "image.png"));
	g_assert_nonnull(strstr(text, "elsewhere.png (not an https link)"));

	at = strstr(text, "Saved to ");
	g_assert_nonnull(at);
	saved = g_strdup(at + strlen("Saved to "));
	line_end = strchr(saved, ':');
	g_assert_nonnull(line_end);
	*line_end = '\0';
	g_assert_true(g_str_has_prefix(saved, fixture.dir));

	image = g_build_filename(saved, "image.png", NULL);
	provenance = g_build_filename(saved, "provenance.yaml", NULL);
	/* provenance and spend are store jobs (VENTURE #416) */
	clawt_store_writer_flush();
	g_assert_true(g_file_test(image, G_FILE_TEST_IS_REGULAR));
	g_assert_true(g_file_test(provenance, G_FILE_TEST_IS_REGULAR));

	state_dir = clawt_config_agent_state_dir(fixture.daemon->config, "alpha");
	spend = clawt_media_spend_path(state_dir);
	clawt_media_spend_since(spend, 0, 0, &micros, NULL, NULL);
	g_assert_cmpint(micros, ==, 40000);

	/*
	 * alpha has no computer, so it is told the path its tools read and
	 * nothing else: offered the guest spelling too, the first live agent
	 * reported /mnt/clawtilla/... back, where nothing exists.
	 */
	g_assert_null(strstr(text, "/mnt/clawtilla"));

	/* with a computer that mounts the exchange, both, each said for what */
	{
		g_autoptr(JsonNode) again = NULL;
		g_autofree gchar *with_computer = NULL;

		g_assert_true(clawt_agent_config_set_string(
			clawt_config_get_agent(fixture.daemon->config, "alpha"),
			"computer.type", "container"));
		again = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
		                   "{\"operation\":\"image\",\"prompt\":\"a chair\"}");
		with_computer = response_text(again);
		g_assert_nonnull(strstr(with_computer, "Saved to "));
		g_assert_nonnull(strstr(with_computer, "(clawtilla_computer_exec) sees it as "
		                                       "/mnt/clawtilla/exchange/alpha/media/"));
	}

	teardown(&fixture);
}

/*
 * VENTURE #416: a finished job's provenance file, its spend line and the
 * job list were written on the daemon's context, in the poll that saw it
 * finish.  They are store jobs now.  With the writer slowed, the answer
 * comes back while none of them is on disk yet -- a synchronous write
 * would already be there -- and a flush puts them all there, the spend
 * read back by the daily caps' own reader.
 */
static void
test_finish_writes_off_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *spend = NULL;
	g_autofree gchar *saved = NULL;
	g_autofree gchar *provenance = NULL;
	gint64 micros = 0;
	const gchar *at;
	gchar *line_end;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");
	state_dir = clawt_config_agent_state_dir(fixture.daemon->config, "alpha");
	spend = clawt_media_spend_path(state_dir);

	clawt_store_writer_set_delay(300);
	response = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                      "{\"operation\":\"image\",\"prompt\":\"a lamp\"}");
	text = response_text(response);

	at = strstr(text, "Saved to ");
	g_assert_nonnull(at);
	saved = g_strdup(at + strlen("Saved to "));
	line_end = strchr(saved, ':');
	g_assert_nonnull(line_end);
	*line_end = '\0';
	provenance = g_build_filename(saved, "provenance.yaml", NULL);

	/* answered; the writes are still queued behind the slow writer */
	g_assert_false(g_file_test(provenance, G_FILE_TEST_EXISTS));
	clawt_media_spend_since(spend, 0, 0, &micros, NULL, NULL);
	g_assert_cmpint(micros, ==, 0);

	clawt_store_writer_set_delay(0);
	clawt_store_writer_flush();
	g_assert_true(g_file_test(provenance, G_FILE_TEST_IS_REGULAR));
	clawt_media_spend_since(spend, 0, 0, &micros, NULL, NULL);
	g_assert_cmpint(micros, ==, 40000);

	teardown(&fixture);
}

/* A job is only the agent's that started it. */
static void
test_job_is_its_own(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) theirs = NULL;
	g_autoptr(JsonNode) unknown = NULL;
	g_autofree gchar *text = NULL;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");
	first = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                   "{\"operation\":\"image\",\"prompt\":\"a desk\"}");

	/* beta has no binding: not offered, so refused on the quick path */
	g_assert_false(offered(&fixture, "beta", "clawtilla_pixellab_job"));

	unknown = call_async(&fixture, "alpha", "clawtilla_pixellab_job",
	                     "{\"job_id\":\"job-999\"}");
	text = response_text(unknown);
	g_assert_nonnull(strstr(text, "no job by that id that you started"));

	theirs = call_async(&fixture, "alpha", "clawtilla_pixellab_job",
	                    "{\"job_id\":\"job-7\"}");
	g_free(text);
	text = response_text(theirs);
	g_assert_nonnull(strstr(text, "is done"));

	teardown(&fixture);
}

/* A picture outside the agent's workspace and the exchange is not sent. */
static void
test_images_stay_inside(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");
	response = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
		"{\"operation\":\"rotate\",\"images\":{\"from_image\":\"/etc/hostname\"}}");
	text = response_text(response);
	g_assert_nonnull(strstr(text, "outside your workspace"));
	g_assert_cmpuint(the_mock->submits, ==, 0);

	teardown(&fixture);
}

/* The paid tool asks; a rule that allows it is still read first. */
static void
test_cost_in_the_question(void)
{
	g_autoptr(JsonObject) args = object_from("{\"operation\":\"rig\"}");
	g_autofree gchar *line = clawt_media_cost_line("meshy", args);

	g_assert_true(g_str_has_prefix(line, "Meshy rig: about 5 credits"));
}

/*
 * A job whose id changes as it goes is polled by its newest id, and the
 * reply names the service's task id a next step needs.
 */
static void
test_newest_id(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) again = NULL;
	g_autofree gchar *text = NULL;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_meshy_*=allow\"]\n");
	first = call_async(&fixture, "alpha", "clawtilla_meshy_generate",
	                   "{\"operation\":\"text-to-3d\",\"prompt\":\"a chair\"}");
	text = response_text(first);
	g_assert_nonnull(strstr(text, "rig_task_id in a next step: r2"));

	again = call_async(&fixture, "alpha", "clawtilla_meshy_job",
	                   "{\"job_id\":\"text-to-3d:p1\"}");
	g_assert_cmpstr(the_mock->last_polled, ==, "text-to-3d:p1:r2");

	teardown(&fixture);
}

/* The directory a reply says it saved to, for reading what is there. */
static gchar *
saved_dir(const gchar *text)
{
	const gchar *at = strstr(text, "Saved to ");
	gchar *dir;
	gchar *end;

	g_assert_nonnull(at);
	dir = g_strdup(at + strlen("Saved to "));
	end = strchr(dir, ':');
	g_assert_nonnull(end);
	*end = '\0';
	return dir;
}

/* Whether a tool response is flagged as an error. */
static gboolean
response_is_error(JsonNode *response)
{
	JsonObject *result = json_object_get_object_member(
		json_node_get_object(response), "result");

	return json_object_get_boolean_member_with_default(result, "isError", FALSE);
}

/*
 * VENTURE #915: retexture's prompt reached Meshy as `prompt`, which v2
 * has no such field for on retexture and refuses with a 400.  It goes
 * as texture_prompt, and one written in params is the one meant.
 */
static void
test_retexture_prompt(void)
{
	g_autoptr(JsonObject) args = object_from(
		"{\"operation\":\"retexture\",\"prompt\":\"rusted iron\","
		"\"params\":{\"input_task_id\":\"t1\"}}");
	g_autoptr(JsonObject) both = object_from(
		"{\"operation\":\"retexture\",\"prompt\":\"rusted iron\","
		"\"params\":{\"texture_prompt\":\"gold leaf\"}}");
	g_autoptr(JsonObject) mesh = object_from(
		"{\"operation\":\"text-to-3d\",\"prompt\":\"a chair\"}");
	g_autoptr(AiMediaRequest) request = NULL;
	g_autoptr(AiMediaRequest) explicit = NULL;
	g_autoptr(AiMediaRequest) model = NULL;

	request = clawt_media_request_new("meshy", args, NULL);
	g_assert_nonnull(request);
	g_assert_null(ai_media_request_get_prompt(request));
	g_assert_cmpstr(ai_media_request_get_param_string(request, "texture_prompt"),
	                ==, "rusted iron");

	explicit = clawt_media_request_new("meshy", both, NULL);
	g_assert_cmpstr(ai_media_request_get_param_string(explicit, "texture_prompt"),
	                ==, "gold leaf");
	g_assert_null(ai_media_request_get_prompt(explicit));

	/* every other operation keeps its prompt as Meshy's `prompt` */
	model = clawt_media_request_new("meshy", mesh, NULL);
	g_assert_cmpstr(ai_media_request_get_prompt(model), ==, "a chair");
	g_assert_false(ai_media_request_has_param(model, "texture_prompt"));
}

/*
 * VENTURE #915: every data: result that was not JSON was named .png, so
 * music-style and music-lyrics (data:text/plain) were saved as pictures.
 */
static void
test_file_names_by_type(void)
{
	g_autofree gchar *text = clawt_media_file_name("lyrics:1",
		"data:text/plain;base64,aGk=");
	g_autofree gchar *style = clawt_media_file_name("style",
		"data:text/plain;charset=utf-8;base64,aGk=");
	g_autofree gchar *json = clawt_media_file_name("tileset",
		"data:application/json;base64,e30=");
	g_autofree gchar *audio = clawt_media_file_name("sound",
		"data:audio/mpeg;base64,AA==");
	g_autofree gchar *unknown = clawt_media_file_name("thing",
		"data:application/x-whatever;base64,AA==");
	g_autofree gchar *upper = clawt_media_file_name("pic",
		"data:IMAGE/PNG;base64,AA==");
	g_autofree gchar *motion = clawt_media_file_name("motion",
		"https://x.invalid/clip.bvh");

	g_assert_cmpstr(text, ==, "lyrics-1.txt");
	g_assert_cmpstr(style, ==, "style.txt");
	g_assert_cmpstr(json, ==, "tileset.json");
	g_assert_cmpstr(audio, ==, "sound.mp3");
	g_assert_cmpstr(unknown, ==, "thing.bin");
	g_assert_cmpstr(upper, ==, "pic.png");
	g_assert_cmpuint(clawt_media_max_bytes_for(motion), ==,
	                 CLAWT_MEDIA_MAX_MODEL_BYTES);
}

/*
 * VENTURE #915, the decision on section 4: one table says what an
 * operation does, and the card follows it.  Paid asks with the price,
 * destructive with a plain confirmation and no price, free not at all.
 */
static void
test_effects(void)
{
	g_autoptr(JsonObject) free_call = object_from(
		"{\"operation\":\"print-analyze\",\"params\":{\"input_task_id\":\"t\"}}");
	g_autoptr(JsonObject) dismiss = object_from(
		"{\"operation\":\"object-dismiss\",\"params\":{\"object_id\":\"ob-pack\"}}");
	g_autoptr(JsonObject) paid = object_from("{\"operation\":\"rig\"}");
	g_autofree gchar *free_line = clawt_media_approval_line("meshy", free_call);
	g_autofree gchar *dismiss_line = clawt_media_approval_line("pixellab", dismiss);
	g_autofree gchar *paid_line = clawt_media_approval_line("meshy", paid);
	g_autofree gchar *cost_line = clawt_media_cost_line("meshy", paid);

	g_assert_cmpint(clawt_media_operation_effect("meshy", "print-analyze"), ==,
	                CLAWT_MEDIA_EFFECT_FREE);
	g_assert_cmpint(clawt_media_operation_effect("pixellab", "object-dismiss"), ==,
	                CLAWT_MEDIA_EFFECT_DESTRUCTIVE);
	g_assert_cmpint(clawt_media_operation_effect("meshy", "rig"), ==,
	                CLAWT_MEDIA_EFFECT_PAID);
	g_assert_cmpint(clawt_media_operation_effect("pixellab", "object-select"), ==,
	                CLAWT_MEDIA_EFFECT_PAID);
	/* the name is per service: PixelLab has no free print-analyze */
	g_assert_cmpint(clawt_media_operation_effect("pixellab", "print-analyze"), ==,
	                CLAWT_MEDIA_EFFECT_PAID);
	/* what the table does not know asks with its price */
	g_assert_cmpint(clawt_media_operation_effect("meshy", "teleport"), ==,
	                CLAWT_MEDIA_EFFECT_PAID);
	g_assert_cmpint(clawt_media_operation_effect("meshy", NULL), ==,
	                CLAWT_MEDIA_EFFECT_PAID);

	g_assert_null(free_line);
	g_assert_nonnull(strstr(dismiss_line, "deletes every candidate of object ob-pack"));
	g_assert_null(strstr(dismiss_line, "credit"));
	g_assert_null(strstr(dismiss_line, "priced"));
	g_assert_null(strchr(dismiss_line, '$'));
	g_assert_cmpstr(paid_line, ==, cost_line);
}

/*
 * The predicate behind the keyed fetch: exactly a PixelLab object's
 * sheet under the client's own base URL, and no look-alike.
 */
static void
test_needs_key(void)
{
	g_assert_true(clawt_media_result_needs_key("pixellab", MOCK_BASE,
		MOCK_BASE "/objects/ob-8/spritesheet"));
	g_assert_true(clawt_media_result_needs_key("pixellab", MOCK_BASE "/",
		MOCK_BASE "/objects/ob-8/spritesheet"));
	/* a character's sheet is public */
	g_assert_false(clawt_media_result_needs_key("pixellab", MOCK_BASE,
		MOCK_BASE "/characters/c1/spritesheet"));
	/* another origin wearing the path */
	g_assert_false(clawt_media_result_needs_key("pixellab", MOCK_BASE,
		"https://cdn.invalid/v2/objects/ob-8/spritesheet"));
	g_assert_false(clawt_media_result_needs_key("pixellab", MOCK_BASE,
		MOCK_BASE ".evil.invalid/objects/ob-8/spritesheet"));
	g_assert_false(clawt_media_result_needs_key("pixellab", MOCK_BASE,
		MOCK_BASE "/objects/a/b/spritesheet"));
	g_assert_false(clawt_media_result_needs_key("pixellab", MOCK_BASE,
		MOCK_BASE "/objects//spritesheet"));
	g_assert_false(clawt_media_result_needs_key("meshy", MOCK_BASE,
		MOCK_BASE "/objects/ob-8/spritesheet"));
	g_assert_false(clawt_media_result_needs_key("pixellab", NULL,
		MOCK_BASE "/objects/ob-8/spritesheet"));
}

/*
 * VENTURE #915: only named results were saved, so a finished rig-check
 * (or print-analyze, or object-select) answered with no files, flagged
 * as an error, and its answer -- the reasons -- reached nobody.
 */
static void
test_output_shown(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *output = NULL;
	g_autofree gchar *contents = NULL;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_meshy_*=allow\"]\n");
	response = call_async(&fixture, "alpha", "clawtilla_meshy_generate",
	                      "{\"operation\":\"rig-check\","
	                      "\"params\":{\"input_task_id\":\"t1\"}}");
	text = response_text(response);

	g_assert_false(response_is_error(response));
	g_assert_nonnull(strstr(text, "is done"));
	g_assert_nonnull(strstr(text, "not a humanoid"));
	g_assert_nonnull(strstr(text, "output.json"));

	dir = saved_dir(text);
	output = g_build_filename(dir, "output.json", NULL);
	clawt_store_writer_flush();
	g_assert_true(g_file_get_contents(output, &contents, NULL, NULL));
	g_assert_nonnull(strstr(contents, "riggable"));

	teardown(&fixture);
}

/*
 * VENTURE #915: an object job that finished as a review was reported as
 * done and nothing more; the agent has to choose before anything
 * happens, so it is told how, with the object's id.
 */
static void
test_review_told(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) review = NULL;
	g_autoptr(JsonNode) expansion = NULL;
	g_autoptr(JsonNode) plain = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *expanded = NULL;
	g_autofree gchar *done = NULL;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");
	review = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                    "{\"operation\":\"object-1\",\"prompt\":\"a potion\"}");
	text = response_text(review);
	g_assert_nonnull(strstr(text, "candidate-0.png"));
	g_assert_nonnull(strstr(text, "waiting for a choice (review)"));
	g_assert_nonnull(strstr(text, "object-select"));
	g_assert_nonnull(strstr(text, "object-dismiss"));
	g_assert_nonnull(strstr(text, "\"object_id\": \"ob-pack\""));
	g_assert_nonnull(strstr(text, "object id, for object_id in a next step: ob-pack"));

	expansion = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                       "{\"operation\":\"object-expand\","
	                       "\"params\":{\"object_id\":\"ob-1\"}}");
	expanded = response_text(expansion);
	g_assert_nonnull(strstr(expanded, "(review-expansion)"));
	g_assert_nonnull(strstr(expanded, "\"object_id\": \"ob-1\"} (no indices)"));

	/* a finished object that is not waiting says nothing of the kind */
	plain = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                   "{\"operation\":\"object-8\",\"prompt\":\"a barrel\"}");
	done = response_text(plain);
	g_assert_null(strstr(done, "waiting for a choice"));

	teardown(&fixture);
}

/*
 * VENTURE #915: a text result (music-style, music-lyrics) is saved as
 * the text it is.
 */
static void
test_text_result_saved(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");
	response = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                      "{\"operation\":\"music-style\",\"prompt\":\"marimba\"}");
	text = response_text(response);
	g_assert_nonnull(strstr(text, "- style.txt"));
	g_assert_null(strstr(text, "style.png"));

	dir = saved_dir(text);
	path = g_build_filename(dir, "style.txt", NULL);
	g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
	g_assert_cmpstr(contents, ==, "slow marimba");

	teardown(&fixture);
}

/* ── The keyed sheet, against a server on a unix socket ─────────── */

/* Every request the sheet server saw: `<path> <auth|anon> `. */
static GString *sheet_requests;

/* Everything logged by the run, to look for the key in. */
static GString *logged;
static GMutex logged_lock;

static GLogWriterOutput
record_writer(GLogLevelFlags log_level, const GLogField *fields,
              gsize n_fields, gpointer user_data)
{
	gsize i;

	g_mutex_lock(&logged_lock);
	for (i = 0; i < n_fields; i++) {
		if (g_strcmp0(fields[i].key, "MESSAGE") == 0 && fields[i].length < 0) {
			g_string_append(logged, fields[i].value);
			g_string_append_c(logged, '\n');
		}
	}
	g_mutex_unlock(&logged_lock);

	return g_log_writer_default(log_level, fields, n_fields, user_data);
}

/* 1 MiB of filler, sent again and again by the endless sheet. */
static gchar filler[1024 * 1024];

static void
sheet_handler(SoupServer *server, SoupServerMessage *message, const char *path,
              GHashTable *query, gpointer user_data)
{
	const gchar *auth = soup_message_headers_get_one(
		soup_server_message_get_request_headers(message), "Authorization");

	(void)server;
	(void)query;
	(void)user_data;

	g_string_append_printf(sheet_requests, "%s %s ", path,
	                       auth == NULL ? "anon"
	                       : g_strcmp0(auth, "Bearer " TEST_PIXELLAB_TOKEN) == 0
	                       ? "auth" : "other-auth");

	if (g_strcmp0(path, "/v2/objects/ob-8/spritesheet") == 0) {
		soup_server_message_set_status(message, 200, NULL);
		soup_server_message_set_response(message, "application/zip",
		                                 SOUP_MEMORY_STATIC, "PK\x03\x04", 4);
	} else if (g_strcmp0(path, "/v2/objects/ob-moved/spritesheet") == 0) {
		/* the same origin, so libsoup would follow it with every header */
		soup_server_message_set_redirect(message, 302, "/elsewhere/sheet");
	} else if (g_strcmp0(path, "/v2/objects/ob-huge/spritesheet") == 0) {
		SoupMessageBody *body = soup_server_message_get_response_body(message);
		guint i;

		/*
		 * More than the cap and never finished: a read that holds the
		 * whole reply waits here for ever (the watchdog), and one that
		 * counts as it reads stops a mebibyte past the cap.
		 */
		soup_server_message_set_status(message, 200, NULL);
		soup_message_headers_set_encoding(
			soup_server_message_get_response_headers(message),
			SOUP_ENCODING_CHUNKED);
		for (i = 0; i < CLAWT_MEDIA_MAX_IMAGE_BYTES / sizeof(filler) + 1; i++)
			soup_message_body_append(body, SOUP_MEMORY_STATIC, filler,
			                         sizeof(filler));
	} else {
		soup_server_message_set_status(message, 404, NULL);
	}
}

typedef struct {
	SoupServer *server;
	gchar      *dir;
} SheetServer;

/*
 * A server on a unix socket that the daemon's media session reaches for
 * http://127.0.0.1/...: the keyed path's base URL is a loopback one, as
 * an integration's `url` may be, and no network socket is opened.
 */
static void
sheet_server_start(SheetServer *sheet, Fixture *fixture, const gchar *object_id)
{
	g_autofree gchar *path = NULL;
	g_autoptr(GSocketAddress) address = NULL;

	sheet->dir = g_dir_make_tmp("clawt-sheet-XXXXXX", NULL);
	path = g_build_filename(sheet->dir, "s.sock", NULL);
	address = g_unix_socket_address_new(path);
	sheet_requests = g_string_new(NULL);

	g_main_context_push_thread_default(fixture->context);
	sheet->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(sheet->server, NULL, sheet_handler, NULL, NULL);
	g_assert_true(soup_server_listen(sheet->server, address, 0, NULL));
	g_clear_object(&fixture->daemon->media_session);
	fixture->daemon->media_session = clawt_http_session_new_with_options(
		"remote-connectable", address, NULL);
	g_main_context_pop_thread_default(fixture->context);

	mock_base = g_strdup("http://127.0.0.1/v2");
	mock_sheet = g_strdup_printf("%s/objects/%s/spritesheet", mock_base,
	                             object_id);
}

static void
sheet_server_stop(SheetServer *sheet, Fixture *fixture)
{
	soup_server_disconnect(sheet->server);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_object(&sheet->server);
	clawt_test_remove_tree(sheet->dir);
	g_free(sheet->dir);
	g_string_free(sheet_requests, TRUE);
	sheet_requests = NULL;
	g_clear_pointer(&mock_base, g_free);
	g_clear_pointer(&mock_sheet, g_free);
}

/*
 * VENTURE #915: a PixelLab object's sprite sheet needs the account's
 * token, and every result was fetched anonymously -- a 401.  The daemon
 * fetches that one path with the key it reads for the service, as the
 * `Authorization: Bearer` header; nothing else it fetches carries it,
 * and the key appears in no reply and no log line.
 */
static void
test_keyed_sheet(void)
{
	Fixture fixture = { 0 };
	SheetServer sheet = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");
	sheet_server_start(&sheet, &fixture, "ob-8");
	g_mutex_lock(&logged_lock);
	g_string_truncate(logged, 0);
	g_mutex_unlock(&logged_lock);

	response = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                      "{\"operation\":\"object-8\",\"prompt\":\"a barrel\"}");
	text = response_text(response);

	/* the sheet, once, with the key; the look-alike never sent at all */
	g_assert_cmpstr(sheet_requests->str, ==, "/v2/objects/ob-8/spritesheet auth ");
	g_assert_nonnull(strstr(text, "- spritesheet.bin"));
	g_assert_nonnull(strstr(text, "other.bin (not an https link)"));
	/* the client was not asked to fetch it: the daemon's bounded read was */
	g_assert_cmpstr(the_mock->downloads->str, ==, "");
	g_assert_null(strstr(text, TEST_PIXELLAB_TOKEN));
	g_mutex_lock(&logged_lock);
	g_assert_null(strstr(logged->str, TEST_PIXELLAB_TOKEN));
	g_mutex_unlock(&logged_lock);

	sheet_server_stop(&sheet, &fixture);
	teardown(&fixture);
}

/*
 * The keyed request refuses a redirect rather than following it with
 * the key on: libsoup keeps every request header across one.  The
 * server's second path is never asked, and the sheet is reported as
 * not saved.
 */
static void
test_keyed_sheet_redirect(void)
{
	Fixture fixture = { 0 };
	SheetServer sheet = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");
	sheet_server_start(&sheet, &fixture, "ob-moved");

	response = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                      "{\"operation\":\"object-8\",\"prompt\":\"a barrel\"}");
	text = response_text(response);

	g_assert_cmpstr(sheet_requests->str, ==,
	                "/v2/objects/ob-moved/spritesheet auth ");
	g_assert_null(strstr(sheet_requests->str, "/elsewhere"));
	g_assert_nonnull(strstr(text, "Not saved: "));
	g_assert_nonnull(strstr(text, "never sends a credential across a redirect"));
	g_assert_nonnull(strstr(text, "spritesheet.bin ("));
	g_assert_null(strstr(text, "- spritesheet.bin"));

	sheet_server_stop(&sheet, &fixture);
	teardown(&fixture);
}

/*
 * The keyed sheet is cut while it is read: the server sends more than
 * the cap and never finishes, so only a read that counts as it goes can
 * answer before the watchdog -- ai-glib's own download reads a reply
 * whole.
 */
static void
test_keyed_sheet_cap(void)
{
	Fixture fixture = { 0 };
	SheetServer sheet = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");
	sheet_server_start(&sheet, &fixture, "ob-huge");

	response = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                      "{\"operation\":\"object-8\",\"prompt\":\"a barrel\"}");
	text = response_text(response);

	g_assert_cmpstr(sheet_requests->str, ==, "/v2/objects/ob-huge/spritesheet auth ");
	g_assert_nonnull(strstr(text, "Not saved: "));
	g_assert_nonnull(strstr(text, "the reply is longer than"));
	g_assert_nonnull(strstr(text, "spritesheet.bin ("));
	g_assert_null(strstr(text, "- spritesheet.bin"));

	sheet_server_stop(&sheet, &fixture);
	teardown(&fixture);
}

/* Writes the 1x1 PNG into alpha's workspace as @name. */
static void
write_picture(Fixture *fixture, const gchar *name)
{
	g_autofree gchar *workspace = clawt_agent_config_get_workspace(
		clawt_config_get_agent(fixture->daemon->config, "alpha"));
	g_autofree gchar *path = g_build_filename(workspace, name, NULL);
	gsize length = 0;
	g_autofree guchar *png = g_base64_decode(PNG_B64, &length);

	g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, (const gchar *)png,
	                                  (gssize)length, NULL));
}

/*
 * VENTURE #915: a field that takes several pictures (image_urls,
 * reference_image_urls, style_images) could not be filled from paths:
 * images.<field> had to be one string.  A list is read path by path,
 * each checked like a single one, and sent as the list the service
 * takes.
 */
static void
test_image_lists(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autoptr(JsonNode) outside = NULL;
	g_autoptr(JsonNode) sent = NULL;
	g_autofree gchar *text = NULL;
	JsonObject *params;
	JsonArray *list;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_meshy_*=allow\"]\n");
	write_picture(&fixture, "front.png");
	write_picture(&fixture, "back.png");

	response = call_async(&fixture, "alpha", "clawtilla_meshy_generate",
	                      "{\"operation\":\"multi-image-to-3d\","
	                      "\"images\":{\"image_urls\":[\"front.png\",\"back.png\"]}}");
	text = response_text(response);
	g_assert_cmpuint(the_mock->submits, ==, 1);

	sent = json_from_string(the_mock->last_operation, NULL);
	params = json_object_has_member(json_node_get_object(sent), "params")
		? json_object_get_object_member(json_node_get_object(sent), "params")
		: json_node_get_object(sent);
	list = json_object_get_array_member(params, "image_urls");
	g_assert_nonnull(list);
	g_assert_cmpuint(json_array_get_length(list), ==, 2);
	g_assert_true(g_str_has_prefix(json_array_get_string_element(list, 0),
	                               "data:image/png;base64,"));

	/* one path outside in the list refuses the whole call */
	outside = call_async(&fixture, "alpha", "clawtilla_meshy_generate",
	                     "{\"operation\":\"multi-image-to-3d\","
	                     "\"images\":{\"image_urls\":[\"front.png\",\"/etc/hostname\"]}}");
	g_free(text);
	text = response_text(outside);
	g_assert_nonnull(strstr(text, "outside your workspace"));
	g_assert_cmpuint(the_mock->submits, ==, 1);

	teardown(&fixture);
}

/* PixelLab's list form: each element the image object one would be. */
static void
test_image_list_pixellab(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-media-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "s.png", NULL);
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, NULL);
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *paths[] = { NULL, NULL, NULL };
	const gchar *roots[] = { NULL, NULL };
	const gchar *none[] = { NULL };
	JsonArray *list;
	gsize length = 0;
	g_autofree guchar *png = g_base64_decode(PNG_B64, &length);

	g_assert_true(g_file_set_contents(path, (const gchar *)png, (gssize)length,
	                                  NULL));
	paths[0] = path;
	paths[1] = path;
	roots[0] = dir;
	roots[1] = dir;
	g_assert_true(clawt_media_request_add_images("pixellab", request,
	                                             "style_images", roots, paths,
	                                             FALSE, &error));
	g_assert_no_error(error);
	{
		g_autofree gchar *json = ai_media_request_to_json(request);
		JsonObject *root;
		JsonObject *params;

		node = json_from_string(json, NULL);
		root = json_node_get_object(node);
		params = json_object_has_member(root, "params")
			? json_object_get_object_member(root, "params") : root;
		g_assert_true(JSON_NODE_HOLDS_ARRAY(json_object_get_member(params,
		                                                       "style_images")));
		list = json_object_get_array_member(params, "style_images");
	}
	g_assert_cmpuint(json_array_get_length(list), ==, 2);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(json_array_get_element(list, 0)));

	g_assert_false(clawt_media_request_add_images("pixellab", request,
	                                              "style_images", none, none,
	                                              FALSE, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);

	clawt_test_remove_tree(dir);
}

/*
 * VENTURE #915, section 4: print-analyze is free and changes nothing,
 * so it runs with no rule and no card -- on the route that cannot wait
 * too, where an asked call is refused.  Before, it was asked like a
 * paid generation.
 */
static void
test_free_runs_unasked(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autoptr(JsonNode) request = tools_call("clawtilla_meshy_generate",
		"{\"operation\":\"print-analyze\",\"params\":{\"input_task_id\":\"t1\"}}");
	g_autoptr(JsonNode) quick = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *quick_text = NULL;
	g_autoptr(GPtrArray) open = NULL;

	setup(&fixture, "");
	response = call_async(&fixture, "alpha", "clawtilla_meshy_generate",
	                      "{\"operation\":\"print-analyze\","
	                      "\"params\":{\"input_task_id\":\"t1\"}}");
	text = response_text(response);
	g_assert_cmpuint(the_mock->submits, ==, 1);
	g_assert_nonnull(strstr(text, "healthy"));
	open = clawt_decision_store_list(fixture.daemon->decisions, TRUE);
	g_assert_cmpuint(open->len, ==, 0);

	/* the quick route is not told a person must answer */
	quick = clawt_mcp_tools_call(fixture.daemon->mcp_tools, "alpha", NULL,
	                             request);
	quick_text = response_text(quick);
	g_assert_null(strstr(quick_text, "needs a person"));

	/* a rule still decides first: an operator can ask about it anyway */
	teardown(&fixture);
}

/* Waits for the first open decision, with a watchdog. */
static ClawtDecision *
wait_for_decision(Fixture *fixture)
{
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline) {
		g_autoptr(GPtrArray) open = clawt_decision_store_list(
			fixture->daemon->decisions, TRUE);

		if (open->len > 0)
			return clawt_decision_copy(g_ptr_array_index(open, 0));
		g_main_context_iteration(fixture->context, FALSE);
	}
	g_error("no decision was asked");
	return NULL;
}

static void
on_called_free(GObject *source, GAsyncResult *result, gpointer data)
{
	on_called(source, result, data);
}

/*
 * VENTURE #915, section 4: object-dismiss deletes every candidate, so
 * it is asked -- with a plain confirmation that says so and no price --
 * and once approved it runs, and a dismissal's empty answer is not an
 * error.
 */
static void
test_destructive_confirms(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) request = tools_call("clawtilla_pixellab_generate",
		"{\"operation\":\"object-dismiss\",\"params\":{\"object_id\":\"ob-pack\"}}");
	g_autoptr(ClawtDecision) card = NULL;
	g_autoptr(JsonNode) frame = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *text = NULL;
	Waiter waiter = { NULL, FALSE };
	GSource *watchdog;
	const gchar *question;

	setup(&fixture, "");
	watchdog = g_timeout_source_new_seconds(20);
	g_source_set_callback(watchdog, on_watchdog, NULL, NULL);
	g_source_attach(watchdog, fixture.context);

	g_main_context_push_thread_default(fixture.context);
	clawt_mcp_tools_call_async(fixture.daemon->mcp_tools, "alpha", NULL,
	                           request, on_called_free, &waiter);
	card = wait_for_decision(&fixture);
	question = clawt_decision_get_question(card);
	g_assert_nonnull(strstr(question, "deletes every candidate of object ob-pack"));
	g_assert_nonnull(strstr(question, "cannot be had back"));
	g_assert_null(strstr(question, "paid"));
	g_assert_null(strstr(question, "priced"));
	g_assert_null(strstr(question, "cost"));
	g_assert_cmpuint(the_mock->submits, ==, 0);

	frame = clawt_ipc_request_new("decision.answer", "a1");
	clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(
		"decision", clawt_decision_get_id(card), "answer", "approve", NULL));
	reply = clawt_daemon_handle_request(fixture.daemon, frame);
	g_assert_false(clawt_ipc_frame_is_error(reply));

	while (!waiter.done)
		g_main_context_iteration(fixture.context, TRUE);
	g_main_context_pop_thread_default(fixture.context);
	g_source_destroy(watchdog);
	g_source_unref(watchdog);

	text = response_text(waiter.response);
	g_assert_cmpuint(the_mock->submits, ==, 1);
	g_assert_false(response_is_error(waiter.response));
	g_assert_nonnull(strstr(text, "nothing to save"));
	json_node_unref(waiter.response);

	teardown(&fixture);
}

/*
 * A paid generation still gets the paid card: the price first.
 */
static void
test_paid_card(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) request = tools_call("clawtilla_meshy_generate",
		"{\"operation\":\"rig\",\"params\":{\"input_task_id\":\"t1\"}}");
	g_autoptr(ClawtDecision) card = NULL;
	g_autoptr(JsonNode) frame = NULL;
	g_autoptr(JsonNode) reply = NULL;
	Waiter waiter = { NULL, FALSE };
	GSource *watchdog;
	const gchar *question;

	setup(&fixture, "");
	watchdog = g_timeout_source_new_seconds(20);
	g_source_set_callback(watchdog, on_watchdog, NULL, NULL);
	g_source_attach(watchdog, fixture.context);

	g_main_context_push_thread_default(fixture.context);
	clawt_mcp_tools_call_async(fixture.daemon->mcp_tools, "alpha", NULL,
	                           request, on_called_free, &waiter);
	card = wait_for_decision(&fixture);
	question = clawt_decision_get_question(card);
	g_assert_nonnull(strstr(question, "Meshy rig: about 5 credits"));
	g_assert_nonnull(strstr(question, "a paid service"));

	frame = clawt_ipc_request_new("decision.answer", "a1");
	clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(
		"decision", clawt_decision_get_id(card), "answer", "deny", NULL));
	reply = clawt_daemon_handle_request(fixture.daemon, frame);
	while (!waiter.done)
		g_main_context_iteration(fixture.context, TRUE);
	g_main_context_pop_thread_default(fixture.context);
	g_source_destroy(watchdog);
	g_source_unref(watchdog);
	g_assert_cmpuint(the_mock->submits, ==, 0);
	json_node_unref(waiter.response);

	teardown(&fixture);
}

/*
 * Jobs a daemon on ai-glib 0.23 saved still resume after the move to
 * API v2: the agent's id and the newest id the record carries
 * (`text-to-3d:<preview>:<refine>`) go to the client as they were
 * stored, and ai-glib keeps those ids working (its own test,
 * /meshy/text-to-3d-old-ids).  A record with no newer id is polled by
 * the agent's.
 */
static void
test_old_jobs_resume(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) refined = NULL;
	g_autoptr(JsonNode) preview = NULL;
	g_autofree gchar *text = NULL;

	setup_with_jobs(&fixture,
		"    policy:\n      rules: [\"clawtilla_meshy_*=allow\"]\n",
		"{\"meshy:text-to-3d:p1\": {\"agent\": \"alpha\", "
		"\"operation\": \"text-to-3d\", \"prompt\": \"a chair\", "
		"\"created\": 1765000000, \"latest\": \"text-to-3d:p1:r2\"},"
		" \"meshy:text-to-3d:p5\": {\"agent\": \"alpha\", "
		"\"operation\": \"text-to-3d\", \"created\": 1765000000}}");

	refined = call_async(&fixture, "alpha", "clawtilla_meshy_job",
	                     "{\"job_id\":\"text-to-3d:p1\"}");
	text = response_text(refined);
	g_assert_cmpstr(the_mock->last_polled, ==, "text-to-3d:p1:r2");
	g_assert_nonnull(strstr(text, "is done"));
	g_assert_nonnull(strstr(text, "rig_task_id in a next step: r2"));

	preview = call_async(&fixture, "alpha", "clawtilla_meshy_job",
	                     "{\"job_id\":\"text-to-3d:p5\"}");
	g_assert_cmpstr(the_mock->last_polled, ==, "text-to-3d:p5");

	teardown(&fixture);
}

static gboolean
note_tick(gpointer data)
{
	gint64 *last_and_gap = data;
	gint64 now = g_get_monotonic_time();

	if (now - last_and_gap[0] > last_and_gap[1])
		last_and_gap[1] = now - last_and_gap[0];
	last_and_gap[0] = now;
	return G_SOURCE_CONTINUE;
}

/*
 * VENTURE #772: a result was written with clawt_write_file_atomic() on
 * the daemon's loop -- up to 200 MB of it.  With its rename held for
 * 400 ms, a 20 ms timer keeps firing while the result is saved, and the
 * file is still there when the call answers.
 *
 * clawt-test: serial /media/daemon/result-saved-off-the-loop
 * Its bound is on wall-clock time.
 */
static void
test_result_saved_off_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *text = NULL;
	gint64 last_and_gap[2] = { 0, 0 };
	GSource *tick;

	setup(&fixture, "    policy:\n      rules: [\"clawtilla_pixellab_*=allow\"]\n");

	slow_name = g_strdup("/image.png");
	g_atomic_int_set(&slow_ms, 400);
	tick = g_timeout_source_new(20);
	g_source_set_callback(tick, note_tick, last_and_gap, NULL);
	g_source_attach(tick, fixture.context);
	last_and_gap[0] = g_get_monotonic_time();

	response = call_async(&fixture, "alpha", "clawtilla_pixellab_generate",
	                      "{\"operation\":\"image\",\"prompt\":\"a slow desk\"}");
	/* the stretch since the last tick counts too: none at all is a stall */
	note_tick(last_and_gap);
	g_source_destroy(tick);
	g_source_unref(tick);
	g_atomic_int_set(&slow_ms, 0);
	g_clear_pointer(&slow_name, g_free);

	text = response_text(response);
	g_assert_nonnull(strstr(text, "image.png"));
	g_test_message("longest gap %" G_GINT64_FORMAT " us, %d writes slowed",
	               last_and_gap[1], g_atomic_int_get(&slowed));
	g_assert_cmpint(g_atomic_int_get(&slowed), >, 0);
	g_assert_cmpint(last_and_gap[1], <, 250 * 1000);

	teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	logged = g_string_new(NULL);
	g_log_set_writer_func(record_writer, NULL, NULL);
	/* the daemon's own key for the fixture's pixellab integration */
	g_setenv("CLAWT_TEST_PIXELLAB", TEST_PIXELLAB_TOKEN, TRUE);
	clawt_test_init(&argc, &argv);

	g_test_add_func("/media/service-for-tool", test_service_for_tool);
	g_test_add_func("/media/request", test_request);
	g_test_add_func("/media/cost-line", test_cost_line);
	g_test_add_func("/media/file-names", test_file_names);
	g_test_add_func("/media/spend", test_spend);
	g_test_add_func("/media/finish-writes-off-the-loop",
	                test_finish_writes_off_the_loop);
	g_test_add_func("/media/cost-in-the-question", test_cost_in_the_question);
	g_test_add_func("/media/daemon/gate", test_gate);
	g_test_add_func("/media/daemon/asks-by-default", test_asks_by_default);
	g_test_add_func("/media/daemon/paid-tools-say-they-wait", test_paid_tools_say_they_wait);
	g_test_add_func("/media/daemon/generate-saves", test_generate_saves);
	g_test_add_func("/media/daemon/result-saved-off-the-loop",
	                test_result_saved_off_the_loop);
	g_test_add_func("/media/daemon/job-is-its-own", test_job_is_its_own);
	g_test_add_func("/media/daemon/images-stay-inside", test_images_stay_inside);
	g_test_add_func("/media/daemon/newest-id", test_newest_id);
	g_test_add_func("/media/retexture-prompt", test_retexture_prompt);
	g_test_add_func("/media/file-names-by-type", test_file_names_by_type);
	g_test_add_func("/media/effects", test_effects);
	g_test_add_func("/media/needs-key", test_needs_key);
	g_test_add_func("/media/image-list-pixellab", test_image_list_pixellab);
	g_test_add_func("/media/daemon/output-shown", test_output_shown);
	g_test_add_func("/media/daemon/review-told", test_review_told);
	g_test_add_func("/media/daemon/text-result-saved", test_text_result_saved);
	g_test_add_func("/media/daemon/keyed-sheet", test_keyed_sheet);
	g_test_add_func("/media/daemon/keyed-sheet-redirect", test_keyed_sheet_redirect);
	g_test_add_func("/media/daemon/keyed-sheet-cap", test_keyed_sheet_cap);
	g_test_add_func("/media/daemon/image-lists", test_image_lists);
	g_test_add_func("/media/daemon/free-runs-unasked", test_free_runs_unasked);
	g_test_add_func("/media/daemon/destructive-confirms", test_destructive_confirms);
	g_test_add_func("/media/daemon/paid-card", test_paid_card);
	g_test_add_func("/media/daemon/old-jobs-resume", test_old_jobs_resume);

	return g_test_run();
}
