/*
 * clawt-grok-store-private.h - Watching the Grok store, for a test
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Deliberately absent from <clawtilla.h> and from PUBLIC_HEADERS: nothing
 * here is API, and nothing in the daemon calls it.  It exists for
 * tests/test-grok.c, which has to show that the daemon never calls the
 * store from its own thread (VENTURE #374) -- and that the daemon's loop
 * keeps running while a store call is slow.  A hook that names the call
 * and the thread it runs on, and that may sleep, answers both.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "integration/clawt-grok-store.h"

G_BEGIN_DECLS

/**
 * ClawtGrokStoreTestHook:
 * @call: the store function being entered, e.g. "clawt_grok_store_due"
 * @user_data: as handed to clawt_grok_store_set_test_hook()
 *
 * Runs at the start of every store call, on the calling thread, before
 * the store's lock is taken -- so a hook that sleeps slows that one call
 * and does not hold the lock against a call on another thread.
 */
typedef void (*ClawtGrokStoreTestHook)(const gchar *call,
                                       gpointer     user_data);

/**
 * clawt_grok_store_set_test_hook: (skip)
 * @hook: (nullable): what to run, or %NULL for nothing
 * @user_data: handed to @hook
 *
 * Test only.  Process-wide: every #ClawtGrokStore runs it, including the
 * one clawt_grok_store_new() is still opening.  Set and cleared from the
 * test's own thread while no store call is in flight.
 */
void clawt_grok_store_set_test_hook(ClawtGrokStoreTestHook hook,
                                    gpointer               user_data);

/**
 * clawt_grok_store_test_hook_run: (skip)
 * @call: what is being entered, as the hook will be told
 *
 * Runs the test hook, if one is set, for something that is not a store
 * call but runs on the store worker too -- `grok.setup` writing the
 * routine key and minting the MCP key (VENTURE #349).  Never holds a
 * store lock.  A no-op when no test set a hook.
 */
void clawt_grok_store_test_hook_run(const gchar *call);

G_END_DECLS
