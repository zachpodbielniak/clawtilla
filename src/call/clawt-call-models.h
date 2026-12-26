/*
 * clawt-call-models.h - Speech models that run on the daemon's machine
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

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * ClawtCallModel: (skip)
 * @name: what `calls.hear.model` or `calls.speak.model` says
 * @hears: whether it writes down speech; it speaks otherwise
 * @uri: where its archive is
 * @sha256: the archive's checksum, in hex
 * @size: the archive's size in bytes
 * @languages: what it understands or speaks, for a person
 * @license: under what terms it comes
 * @about: a line about it
 *
 * A model that is known to work, and can be fetched.
 *
 * Since: 0.107.0
 */
typedef struct {
	const gchar *name;
	gboolean     hears;
	const gchar *uri;
	const gchar *sha256;
	guint64      size;
	const gchar *languages;
	const gchar *license;
	const gchar *about;
} ClawtCallModel;

/**
 * ClawtCallModelProgress: (skip)
 * @done: bytes so far
 * @user_data: the caller's
 */
typedef void (*ClawtCallModelProgress)(guint64 done, gpointer user_data);

/**
 * clawt_call_model_count: (skip)
 *
 * Returns: how many there are
 *
 * Since: 0.107.0
 */
guint clawt_call_model_count(void);

/**
 * clawt_call_model_nth: (skip)
 * @index: which, below clawt_call_model_count()
 *
 * Returns: (transfer none) (nullable): the model
 *
 * Since: 0.107.0
 */
const ClawtCallModel *clawt_call_model_nth(guint index);

/**
 * clawt_call_model_find: (skip)
 * @name: a name
 *
 * Returns: (transfer none) (nullable): the model of that name
 *
 * Since: 0.107.0
 */
const ClawtCallModel *clawt_call_model_find(const gchar *name);

/**
 * clawt_call_model_is_there: (skip)
 * @model: a model
 * @directory: clawt_config_call_models_dir()
 *
 * Returns: whether it has been fetched
 *
 * Since: 0.107.0
 */
gboolean clawt_call_model_is_there(const ClawtCallModel *model,
                                   const gchar          *directory);

/**
 * clawt_call_model_save: (skip)
 * @model: a model
 * @archive: the bytes of its archive
 * @directory: where models are kept; made when it is not there
 * @progress: (nullable) (scope call): told how far it is
 * @user_data: for @progress
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * Reads @archive to its end, and unpacks it only when it is exactly the one
 * @model names.  Nothing is left behind when it is not.  Blocks.
 *
 * Returns: %TRUE when the model is there
 *
 * Since: 0.107.0
 */
gboolean clawt_call_model_save(const ClawtCallModel    *model,
                               GInputStream            *archive,
                               const gchar             *directory,
                               ClawtCallModelProgress   progress,
                               gpointer                 user_data,
                               GCancellable            *cancellable,
                               GError                 **error);

/**
 * clawt_call_model_download: (skip)
 * @model: a model
 * @directory: where models are kept
 * @progress: (nullable) (scope call): told how far it is
 * @user_data: for @progress
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * Fetches @model, and saves it with clawt_call_model_save().  Blocks.
 *
 * Returns: %TRUE when the model is there
 *
 * Since: 0.107.0
 */
gboolean clawt_call_model_download(const ClawtCallModel    *model,
                                   const gchar             *directory,
                                   ClawtCallModelProgress   progress,
                                   gpointer                 user_data,
                                   GCancellable            *cancellable,
                                   GError                 **error);

G_END_DECLS
