/*
 * clawt-call-models.c - Speech models that run on the daemon's machine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A model is a file somebody else made that a parser written in C++ is
 * going to read, so one that is not byte for byte the one that was tried
 * here is not unpacked at all.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <libsoup/soup.h>

#include "clawt-http.h"
#include "call/clawt-call-models.h"

#define RELEASES "https://github.com/k2-fsa/sherpa-onnx/releases/download/"

/* Each of these has been talked to; add none that has not. */
static const ClawtCallModel models[] = {
	{ "sherpa-onnx-streaming-zipformer-en-2023-06-26", TRUE,
	  RELEASES "asr-models/sherpa-onnx-streaming-zipformer-en-2023-06-26"
	  ".tar.bz2",
	  "639e25b578e9e997131402199419c13a941f8e4e198e2da1ce57dbf5cf401282",
	  G_GUINT64_CONSTANT(310414022), "English", "Apache-2.0",
	  "writes while you speak; the quickest to answer" },
	{ "sherpa-onnx-nemo-parakeet-tdt-0.6b-v3-int8", TRUE,
	  RELEASES "asr-models/sherpa-onnx-nemo-parakeet-tdt-0.6b-v3-int8"
	  ".tar.bz2",
	  "45894326b0394a80b928be7f80dad937e94275acd0ebbd8de356c95f4d539f9d",
	  G_GUINT64_CONSTANT(488140948), "25 European languages", "CC-BY-4.0",
	  "writes when you pause, with punctuation; the most accurate" },
	{ "kokoro-int8-en-v0_19", FALSE,
	  RELEASES "tts-models/kokoro-int8-en-v0_19.tar.bz2",
	  "c9f0dd393615805b0bab050c340834d5e684e732aec91c0e860cd30e982c08bd",
	  G_GUINT64_CONSTANT(103248205), "English", "Apache-2.0",
	  "eleven voices, 0 to 10; sounds best and takes the most computing" },
	{ "vits-piper-en_US-amy-low", FALSE,
	  RELEASES "tts-models/vits-piper-en_US-amy-low.tar.bz2",
	  "c70f5284a09a7fd4ed203b39b2ff51cac1432b422b852eb647b481dade3cf639",
	  G_GUINT64_CONSTANT(67095344), "English", "see its MODEL_CARD",
	  "one voice; quick on any machine" }
};

guint
clawt_call_model_count(void)
{
	return G_N_ELEMENTS(models);
}

const ClawtCallModel *
clawt_call_model_nth(guint index)
{
	return index < G_N_ELEMENTS(models) ? &models[index] : NULL;
}

const ClawtCallModel *
clawt_call_model_find(const gchar *name)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(models); i++)
		if (g_strcmp0(models[i].name, name) == 0)
			return &models[i];
	return NULL;
}

gboolean
clawt_call_model_is_there(const ClawtCallModel *model, const gchar *directory)
{
	g_autofree gchar *path = NULL;

	g_return_val_if_fail(model != NULL, FALSE);
	g_return_val_if_fail(directory != NULL, FALSE);

	/* It gets the name last, when all of it is there. */
	path = g_build_filename(directory, model->name, NULL);
	return g_file_test(path, G_FILE_TEST_IS_DIR);
}

/* @archive into the file @path; %FALSE unless it is the one that is meant. */
static gboolean
fetch(const ClawtCallModel *model, GInputStream *archive, const gchar *path,
      ClawtCallModelProgress progress, gpointer user_data,
      GCancellable *cancellable, GError **error)
{
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autoptr(GChecksum) checksum = g_checksum_new(G_CHECKSUM_SHA256);
	g_autoptr(GFileOutputStream) out = NULL;
	g_autofree guint8 *buffer = g_malloc(256 * 1024);
	guint64 done = 0;
	gssize got;

	out = g_file_create(file, G_FILE_CREATE_PRIVATE, cancellable, error);
	if (out == NULL)
		return FALSE;
	while ((got = g_input_stream_read(archive, buffer, 256 * 1024,
	                                  cancellable, error)) > 0) {
		done += (guint64)got;
		/* Not one byte more is written than there should be. */
		if (done > model->size)
			break;
		g_checksum_update(checksum, buffer, got);
		if (!g_output_stream_write_all(G_OUTPUT_STREAM(out), buffer,
		                               (gsize)got, NULL, cancellable, error))
			return FALSE;
		if (progress != NULL)
			progress(done, user_data);
	}
	if (got < 0 ||
	    !g_output_stream_close(G_OUTPUT_STREAM(out), cancellable, error))
		return FALSE;
	if (done < model->size) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s stopped after %" G_GUINT64_FORMAT " of %"
		            G_GUINT64_FORMAT " bytes; nothing was kept", model->name,
		            done, model->size);
		return FALSE;
	}
	if (done > model->size ||
	    !g_str_equal(g_checksum_get_string(checksum), model->sha256)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "what came is not the %s that is known here (its "
		            "checksum is different), so it was thrown away",
		            model->name);
		return FALSE;
	}
	return TRUE;
}

static gboolean
unpack(const gchar *path, const gchar *into, GCancellable *cancellable,
       GError **error)
{
	g_autoptr(GSubprocess) tar = g_subprocess_new(
		G_SUBPROCESS_FLAGS_STDERR_PIPE, error, "tar", "--extract",
		"--no-same-owner", "--no-same-permissions", "--file", path,
		"--directory", into, NULL);
	g_autofree gchar *complaint = NULL;

	if (tar == NULL)
		return FALSE;
	if (!g_subprocess_communicate_utf8(tar, NULL, cancellable, NULL,
	                                   &complaint, error)) {
		g_subprocess_force_exit(tar);
		return FALSE;
	}
	if (!g_subprocess_get_successful(tar)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "it could not be unpacked: %s", g_strstrip(complaint));
		return FALSE;
	}
	return TRUE;
}

gboolean
clawt_call_model_save(const ClawtCallModel *model, GInputStream *archive,
                      const gchar *directory, ClawtCallModelProgress progress,
                      gpointer user_data, GCancellable *cancellable,
                      GError **error)
{
	g_autofree gchar *work = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *made = NULL;
	g_autofree gchar *final = NULL;
	gboolean ok = FALSE;

	g_return_val_if_fail(model != NULL, FALSE);
	g_return_val_if_fail(G_IS_INPUT_STREAM(archive), FALSE);
	g_return_val_if_fail(directory != NULL, FALSE);

	/* On the same disk, so that the last step is a rename. */
	work = g_build_filename(directory, ".fetch-XXXXXX", NULL);
	if (g_mkdir_with_parents(directory, 0755) != 0 ||
	    g_mkdtemp_full(work, 0700) == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s cannot be written: %s", directory,
		            g_strerror(errno));
		return FALSE;
	}
	path = g_build_filename(work, "archive", NULL);
	made = g_build_filename(work, model->name, NULL);
	final = g_build_filename(directory, model->name, NULL);

	if (fetch(model, archive, path, progress, user_data, cancellable,
	          error) &&
	    unpack(path, work, cancellable, error)) {
		if (!g_file_test(made, G_FILE_TEST_IS_DIR))
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "its archive holds no %s", model->name);
		else if (g_rename(made, final) != 0)
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "%s cannot be written: %s", final,
			            g_strerror(errno));
		else
			ok = TRUE;
	}
	clawt_remove_tree(work, directory, NULL);
	return ok;
}

gboolean
clawt_call_model_download(const ClawtCallModel *model, const gchar *directory,
                          ClawtCallModelProgress progress, gpointer user_data,
                          GCancellable *cancellable, GError **error)
{
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GInputStream) body = NULL;

	g_return_val_if_fail(model != NULL, FALSE);

	/* A release's file is served from another host than its page. */
	message = clawt_http_message_new(SOUP_METHOD_GET, model->uri,
	                                 CLAWT_HTTP_NO_CREDENTIALS);
	if (message == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is not an address", model->uri);
		return FALSE;
	}
	session = clawt_http_session_new();
	body = soup_session_send(session, message, cancellable, error);
	if (body == NULL)
		return FALSE;
	if (soup_message_get_status(message) != SOUP_STATUS_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s answered %u %s", model->uri,
		            (guint)soup_message_get_status(message),
		            soup_message_get_reason_phrase(message));
		return FALSE;
	}
	return clawt_call_model_save(model, body, directory, progress, user_data,
	                             cancellable, error);
}
