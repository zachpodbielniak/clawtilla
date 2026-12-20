/*
 * clawt-model-catalog-private.h - The model fetch, with its provider given
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Deliberately absent from <clawtilla.h> and from PUBLIC_HEADERS: a seam
 * for tests/test-model-catalog.c, which needs a provider that answers
 * late without a network to be late on.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <ai-glib.h>

G_BEGIN_DECLS

/**
 * clawt_model_catalog_fetch_models_from: (skip)
 * @provider: the provider to ask
 * @provider_id: its name, for messages
 * @context: (nullable): the context to wait on; the thread-default when
 *   %NULL
 * @timeout_seconds: how long to wait, 0 for fifteen seconds
 * @error: return location for a #GError
 *
 * clawt_model_catalog_fetch_models() with the provider already made.
 *
 * Returns: (transfer full) (nullable): the model ids
 */
GStrv clawt_model_catalog_fetch_models_from(AiProvider    *provider,
                                            const gchar   *provider_id,
                                            GMainContext  *context,
                                            guint          timeout_seconds,
                                            GError       **error);

G_END_DECLS
