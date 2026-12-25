/*
 * clawt-secret-cache-private.h - Test seam for the secret cache
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Deliberately absent from <clawtilla.h> and from PUBLIC_HEADERS: a test
 * that waited for a value to be a day old would not be run.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include "config/clawt-secret-cache.h"

G_BEGIN_DECLS

/**
 * clawt_secret_cache_test_age: (skip)
 * @self: a #ClawtSecretCache
 * @usec: how much longer ago everything it remembers happened
 *
 * Test only.
 */
void clawt_secret_cache_test_age(ClawtSecretCache *self, gint64 usec);

G_END_DECLS
