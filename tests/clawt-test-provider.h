/*
 * clawt-test-provider.h - A mock provider that says what it was asked
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * AiMockProvider answers from a script and ignores everything else about
 * the request, which is how a turn cap passed as max_tokens -- two tokens
 * for the summariser, twenty for the synthesizer -- went through every
 * test: the mock never looked.  This one records what a real provider
 * would have been held to, and which thread asked.
 *
 * And it answers on the context the request was made on, as a real
 * provider's HTTP session does.  AiMockProvider answers from g_idle_add(),
 * on the global default, so code that ran its model call on a worker
 * iterating the global default -- the daemon's loop -- passed with it,
 * and code that does it properly on a private context never hears back.
 * @delay_ms holds each answer back, so a test has a window in which to
 * see whether a model call ties up a loop it should not.  Include it from
 * one test file per binary.
 */

#ifndef CLAWT_TEST_PROVIDER_H
#define CLAWT_TEST_PROVIDER_H

#include <ai-glib.h>

#define CLAWT_TEST_TYPE_PROVIDER (clawt_test_provider_get_type())
G_DECLARE_FINAL_TYPE(ClawtTestProvider, clawt_test_provider, CLAWT_TEST,
                     PROVIDER, GObject)

struct _ClawtTestProvider {
	GObject         parent_instance;
	GQueue         *script;          /* ClawtTestProviderReply, owned */
	guint           delay_ms;        /* held back this long per answer */
	gint            last_max_tokens; /* -1 until a request arrives */
	guint           calls;
	GThread        *owner;           /* the thread that made the provider */
	guint           calls_off_owner; /* requests from any other thread */
	gboolean        hold_models;     /* list_models never answers by itself */
	GTask          *held_models;     /* the listing being held, if any */
	GMainContext   *models_asked_on; /* thread-default at list_models */
};

/* One scripted answer: a tool call when @tool is set, else text. */
typedef struct {
	gchar *tool;
	gchar *text;   /* the tool's input JSON, or the reply text */
} ClawtTestProviderReply;

static void clawt_test_provider_iface_init(AiProviderInterface *iface);

G_DEFINE_TYPE_WITH_CODE(ClawtTestProvider, clawt_test_provider,
                        G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
                                              clawt_test_provider_iface_init))

static AiProviderType
clawt_test_provider_type(AiProvider *self)
{
	(void)self;
	return AI_PROVIDER_CLAUDE;
}

static const gchar *
clawt_test_provider_name(AiProvider *self)
{
	(void)self;
	return "clawt-test";
}

static const gchar *
clawt_test_provider_model(AiProvider *self)
{
	(void)self;
	return "clawt-test-model";
}

static void
clawt_test_provider_reply_free(gpointer data)
{
	ClawtTestProviderReply *reply = data;

	/* NULL once the script has run out. */
	if (reply == NULL)
		return;

	g_free(reply->tool);
	g_free(reply->text);
	g_free(reply);
}

/* Answers the held request, on the context it was made on. */
static gboolean
clawt_test_provider_release(gpointer data)
{
	GTask *task = data;
	ClawtTestProviderReply *reply = g_task_get_task_data(task);
	g_autoptr(AiResponse) response = ai_response_new("test-id",
	                                                 "clawt-test-model");

	if (reply != NULL && reply->tool != NULL) {
		g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string(
			"test-tool-1", reply->tool, reply->text);

		ai_response_add_content_block(
			response, (AiContentBlock *)g_steal_pointer(&use));
	} else {
		g_autoptr(AiTextContent) text = ai_text_content_new(
			(reply != NULL) ? reply->text : "(script exhausted)");

		ai_response_add_content_block(
			response, (AiContentBlock *)g_steal_pointer(&text));
	}

	g_task_return_pointer(task, g_steal_pointer(&response),
	                      g_object_unref);
	g_object_unref(task);

	return G_SOURCE_REMOVE;
}

static void
clawt_test_provider_chat_async(AiProvider *provider, GList *messages,
                               const gchar *system_prompt, gint max_tokens,
                               GList *tools, GCancellable *cancellable,
                               GAsyncReadyCallback callback,
                               gpointer user_data)
{
	ClawtTestProvider *self = CLAWT_TEST_PROVIDER(provider);
	GSource *source;
	GTask *task;

	(void)messages;
	(void)system_prompt;
	(void)tools;

	self->last_max_tokens = max_tokens;
	self->calls++;

	if (g_thread_self() != self->owner)
		self->calls_off_owner++;

	/*
	 * Both on the thread-default, the context a real provider's answer
	 * would arrive on.  NULL is the global default, which is the point:
	 * a caller on a worker with none pushed is waiting on the daemon's
	 * loop.
	 */
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_task_data(task, g_queue_pop_head(self->script),
	                     clawt_test_provider_reply_free);

	source = g_timeout_source_new(self->delay_ms);
	g_source_set_callback(source, clawt_test_provider_release, task, NULL);
	g_source_attach(source, g_main_context_get_thread_default());
	g_source_unref(source);
}

static AiResponse *
clawt_test_provider_chat_finish(AiProvider *provider, GAsyncResult *result,
                                GError **error)
{
	(void)provider;

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* A model list a cancelled task drops unread is freed, not leaked. */
static void
clawt_test_provider_free_models(gpointer data)
{
	g_list_free_full(data, g_free);
}

static void
clawt_test_provider_list_models_async(AiProvider *provider,
                                      GCancellable *cancellable,
                                      GAsyncReadyCallback callback,
                                      gpointer user_data)
{
	ClawtTestProvider *self = CLAWT_TEST_PROVIDER(provider);
	GTask *task = g_task_new(self, cancellable, callback, user_data);

	self->models_asked_on = g_main_context_get_thread_default();

	if (self->hold_models) {
		g_clear_object(&self->held_models);
		self->held_models = task;
		return;
	}

	g_task_return_pointer(task,
	                      g_list_append(NULL, g_strdup("clawt-test-model")),
	                      clawt_test_provider_free_models);
	g_object_unref(task);
}

static GList *
clawt_test_provider_list_models_finish(AiProvider *provider,
                                       GAsyncResult *result, GError **error)
{
	(void)provider;

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* Answers a held listing now, as a provider that was merely slow. */
static inline void
clawt_test_provider_release_models(ClawtTestProvider *self)
{
	GTask *task = g_steal_pointer(&self->held_models);

	if (task == NULL)
		return;
	g_task_return_pointer(task,
	                      g_list_append(NULL, g_strdup("late-model")),
	                      clawt_test_provider_free_models);
	g_object_unref(task);
}

static void
clawt_test_provider_iface_init(AiProviderInterface *iface)
{
	iface->get_provider_type = clawt_test_provider_type;
	iface->get_name = clawt_test_provider_name;
	iface->get_default_model = clawt_test_provider_model;
	iface->chat_async = clawt_test_provider_chat_async;
	iface->chat_finish = clawt_test_provider_chat_finish;
	iface->list_models_async = clawt_test_provider_list_models_async;
	iface->list_models_finish = clawt_test_provider_list_models_finish;
}

static void
clawt_test_provider_dispose(GObject *object)
{
	ClawtTestProvider *self = CLAWT_TEST_PROVIDER(object);

	if (self->script != NULL) {
		g_queue_free_full(self->script, clawt_test_provider_reply_free);
		self->script = NULL;
	}
	g_clear_object(&self->held_models);

	G_OBJECT_CLASS(clawt_test_provider_parent_class)->dispose(object);
}

static void
clawt_test_provider_class_init(ClawtTestProviderClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = clawt_test_provider_dispose;
}

static void
clawt_test_provider_init(ClawtTestProvider *self)
{
	self->script = g_queue_new();
	self->last_max_tokens = -1;
	self->owner = g_thread_self();
}

/* A provider answering from an empty script. */
static inline ClawtTestProvider *
clawt_test_provider_new(guint delay_ms)
{
	ClawtTestProvider *self = g_object_new(CLAWT_TEST_TYPE_PROVIDER, NULL);

	self->delay_ms = delay_ms;

	return self;
}

/* Scripts a text answer. */
static inline void
clawt_test_provider_push_text(ClawtTestProvider *self, const gchar *text)
{
	ClawtTestProviderReply *reply = g_new0(ClawtTestProviderReply, 1);

	reply->text = g_strdup(text);
	g_queue_push_tail(self->script, reply);
}

/* Scripts a call to @tool with @input_json. */
static inline void
clawt_test_provider_push_tool_use(ClawtTestProvider *self, const gchar *tool,
                                  const gchar *input_json)
{
	ClawtTestProviderReply *reply = g_new0(ClawtTestProviderReply, 1);

	reply->tool = g_strdup(tool);
	reply->text = g_strdup(input_json);
	g_queue_push_tail(self->script, reply);
}

/*
 * A spy on the global default context: counts how often it is
 * dispatched by a thread other than the one that armed it.  That is a
 * worker running the daemon's own loop -- the clawt_connection_probe()
 * shape in AGENTS.md.
 */
typedef struct {
	GThread  *owner;
	guint     off_owner;
	GSource  *source;
} ClawtTestLoopSpy;

static gboolean
clawt_test_loop_spy_tick(gpointer data)
{
	ClawtTestLoopSpy *spy = data;

	if (g_thread_self() != spy->owner)
		g_atomic_int_inc((gint *)&spy->off_owner);

	return G_SOURCE_CONTINUE;
}

static inline void
clawt_test_loop_spy_start(ClawtTestLoopSpy *spy)
{
	spy->owner = g_thread_self();
	spy->off_owner = 0;
	spy->source = g_timeout_source_new(2);
	g_source_set_callback(spy->source, clawt_test_loop_spy_tick, spy, NULL);
	g_source_attach(spy->source, NULL);
}

static inline void
clawt_test_loop_spy_stop(ClawtTestLoopSpy *spy)
{
	g_source_destroy(spy->source);
	g_clear_pointer(&spy->source, g_source_unref);
}

#endif /* CLAWT_TEST_PROVIDER_H */
