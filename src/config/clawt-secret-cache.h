/*
 * clawt-secret-cache.h - Secrets asked for without waiting on the loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A `{command: "pass show ..."}` reference runs a program, and a password
 * manager that is locked waits for its whole timeout.  Everything that
 * reads a secret on a main loop reads it here, so that one place knows
 * the three rules:
 *
 *   - a program is run on a worker, never on the loop; a file or an
 *     environment variable is read where it is asked for, since that is
 *     not a wait;
 *   - one that fails keeps the value that last worked, and says so;
 *   - one that has no value yet is an error, never an empty secret.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"
#include "config/clawt-secret-ref.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_SECRET_CACHE (clawt_secret_cache_get_type())

G_DECLARE_FINAL_TYPE(ClawtSecretCache, clawt_secret_cache, CLAWT,
                     SECRET_CACHE, GObject)

/**
 * ClawtSecretCacheFunc:
 * @cache: the cache that was asked
 * @user_data: what was passed with it
 *
 * Called when a secret asked for has been answered, one way or the other.
 * For as long as it runs clawt_secret_cache_is_ready() is %TRUE for that
 * secret, and clawt_secret_cache_read() has the value or the reason.
 *
 * Since: 0.106.0
 */
typedef void (*ClawtSecretCacheFunc)(ClawtSecretCache *cache,
                                     gpointer          user_data);

/**
 * clawt_secret_cache_new:
 *
 * A cache whose answers arrive on the main context that is thread-default
 * now.
 *
 * Returns: (transfer full): a new #ClawtSecretCache
 *
 * Since: 0.106.0
 */
ClawtSecretCache *
clawt_secret_cache_new(void);

/**
 * clawt_secret_cache_set_config:
 * @self: a #ClawtSecretCache
 * @config: where `secrets.dir` and `secrets.command_timeout_seconds` are
 *
 * What is kept stays: it is kept under its reference, so an edit that
 * points something at another secret can never be given the old one.
 *
 * Since: 0.106.0
 */
void
clawt_secret_cache_set_config(ClawtSecretCache *self,
                              ClawtConfig      *config);

/**
 * clawt_secret_cache_is_ready:
 * @self: a #ClawtSecretCache
 * @ref: (nullable): the secret
 *
 * Whether clawt_secret_cache_read() has a current answer.  Always for a
 * file or an environment variable; for a program, when it answered in
 * the last minute, failed in the last fifteen seconds, or is having its
 * answer handed out right now.
 *
 * Returns: %FALSE when it should be asked for first
 *
 * Since: 0.106.0
 */
gboolean
clawt_secret_cache_is_ready(ClawtSecretCache *self,
                            ClawtSecretRef   *ref);

/**
 * clawt_secret_cache_is_current:
 * @self: a #ClawtSecretCache
 * @ref: the secret
 *
 * Whether the last attempt to read it worked, so that what
 * clawt_secret_cache_read() returned is what it is and not what it was.
 * Something that keeps the value for longer than one use asks this first.
 *
 * Returns: %FALSE for one that failed or was never read
 *
 * Since: 0.106.0
 */
gboolean
clawt_secret_cache_is_current(ClawtSecretCache *self,
                              ClawtSecretRef   *ref);

/**
 * clawt_secret_cache_is_asking:
 * @self: a #ClawtSecretCache
 * @ref: the secret
 *
 * Returns: whether its program is running now
 *
 * Since: 0.106.0
 */
gboolean
clawt_secret_cache_is_asking(ClawtSecretCache *self,
                             ClawtSecretRef   *ref);

/**
 * clawt_secret_cache_read:
 * @self: a #ClawtSecretCache
 * @ref: the secret
 * @used_by: what needs it, for the log
 * @error: (out) (optional): why there is none
 *
 * The value that last worked, without waiting for anything.  A program
 * that has never been asked, or that failed more than fifteen seconds
 * ago, is started in the background, so a later call can have it.
 *
 * What last worked is given through a failure for a day after the first
 * one, and after clawt_secret_cache_expire() only while the failure may
 * be for now: a program that timed out or left with an error.
 *
 * Returns: (transfer full) (nullable): the secret, for the caller to wipe
 *
 * Since: 0.106.0
 */
gchar *
clawt_secret_cache_read(ClawtSecretCache  *self,
                        ClawtSecretRef    *ref,
                        const gchar       *used_by,
                        GError           **error);

/**
 * clawt_secret_cache_ask:
 * @self: a #ClawtSecretCache
 * @ref: the secret
 * @used_by: what needs it, for the log
 * @func: (scope async): called once it is answered
 * @user_data: for @func
 *
 * Asks for the secret and calls @func when there is an answer: before
 * this returns when it is ready, else on the cache's context.  Everybody
 * who asks while a program runs waits for that one run.
 *
 * Since: 0.106.0
 */
void
clawt_secret_cache_ask(ClawtSecretCache     *self,
                       ClawtSecretRef       *ref,
                       const gchar          *used_by,
                       ClawtSecretCacheFunc  func,
                       gpointer              user_data);

/**
 * clawt_secret_cache_refresh:
 * @self: a #ClawtSecretCache
 * @ref: the secret
 * @used_by: what needs it, for the log
 *
 * Reads it again because it may have changed: at once, or once more
 * after the run under way.
 *
 * Since: 0.106.0
 */
void
clawt_secret_cache_refresh(ClawtSecretCache *self,
                           ClawtSecretRef   *ref,
                           const gchar      *used_by);

/**
 * clawt_secret_cache_expire:
 * @self: a #ClawtSecretCache
 *
 * Makes every answer kept an old one, because somebody asked for the
 * configuration to be read again: each is asked for before it is next
 * used.  One that turns out to be gone -- no file, no variable, a program
 * that answers with nothing -- is then gone here as well.
 *
 * Since: 0.106.0
 */
void
clawt_secret_cache_expire(ClawtSecretCache *self);

/**
 * clawt_secret_cache_keep:
 * @self: a #ClawtSecretCache
 * @used: (element-type utf8 utf8): the secrets still named, as
 *   clawt_secret_ref_describe() spells them
 *
 * Forgets every other secret, wiping it.  One being asked for goes when
 * its answer has been handed out.
 *
 * Since: 0.106.0
 */
void
clawt_secret_cache_keep(ClawtSecretCache *self,
                        GHashTable       *used);

G_END_DECLS
