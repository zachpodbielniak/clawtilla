/*
 * clawt-usage-private.h - What the usage readers share, inside the library
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Not scanned and not installed.  One spelling of a number for the
 * ledger's rows and the Spend page's cards, so the two cannot drift.
 */

#pragma once

#include <glib.h>

#include "usage/clawt-usage.h"

G_BEGIN_DECLS

/* 4210 -> "4,210": a column of token counts is read, not parsed */
G_GNUC_INTERNAL
gchar *clawt_usage_grouped_digits(gint64 value);

/*
 * A test seam: called with each state directory as
 * clawt_usage_database_paths() is about to list it, on whichever thread
 * does the listing.  A test uses it to see that thread, or to make the
 * listing slow.  %NULL removes it.  Not for production use.
 */
typedef void (*ClawtUsageScanHook)(const gchar *state_dir,
                                   gpointer     user_data);

void clawt_usage_set_scan_hook(ClawtUsageScanHook hook, gpointer user_data);

/*
 * When the agent whose state directory is @state_dir last finished a
 * turn, in seconds since the epoch; 0 for never, or for a history that
 * cannot be read.  One row from its live database and one from each a
 * reset moved aside.  Reads the disk: for a worker, not the daemon's loop.
 */
gint64 clawt_usage_read_last_turn(const gchar *state_dir);

/*
 * ClawtUsageDrainedFunc:
 * @usage: the #ClawtUsage drained
 * @agent_id: whose usage
 * @cost_micros: what @agent_id spent since the previous drain; 0 on the
 *   first sight of it, which only sets the watermark
 * @user_data: as given to clawt_usage_drain_tagged_async()
 *
 * Where an asynchronous drain lands, on the context that asked for it.
 */
typedef void (*ClawtUsageDrainedFunc)(ClawtUsage  *usage,
                                      const gchar *agent_id,
                                      gint64       cost_micros,
                                      gpointer     user_data);

/*
 * ClawtUsageRowFunc:
 * @agent_id: whose turn
 * @room: (nullable): the room libreclaw recorded it in
 * @channel: (nullable): the channel it came in on
 * @recorded_at: when the turn ended, in unix seconds.  Not when the row
 *   was written, which may be after the turn's reply went out
 * @cost_micros: what it cost; 0 when the provider did not say
 * @user_data: as given to clawt_usage_drain_tagged_async()
 *
 * As #ClawtUsageOriginFunc, told which turn as well: a drain finds every
 * turn since the last one, and they need not be the replying one's.
 *
 * Returns: (transfer full) (nullable): the turn's origin, or %NULL to
 *   write no tag for it
 */
typedef ClawtUsageOrigin *(*ClawtUsageRowFunc)(const gchar *agent_id,
                                               const gchar *room,
                                               const gchar *channel,
                                               gint64       recorded_at,
                                               gint64       cost_micros,
                                               gpointer     user_data);

/*
 * clawt_usage_drain_tagged_async:
 * @self: a #ClawtUsage
 * @agent_id: whose usage to read
 * @db_path: that agent's libreclaw database
 * @origin: (nullable): told of each new turn, oldest first, and tags it
 * @done: (nullable): called with the cost once the new turns are tagged
 * @user_data: for @origin and @done
 * @destroy: (nullable): frees @user_data after @done
 *
 * clawt_usage_drain_tagged() with the database read on the store writer
 * (VENTURE #361) and nothing read on the calling thread.  @origin and
 * @done run on the calling thread's default main context, in that
 * order; drains run, and land, in the order they were asked for.
 */
void clawt_usage_drain_tagged_async(ClawtUsage            *self,
                                    const gchar           *agent_id,
                                    const gchar           *db_path,
                                    ClawtUsageRowFunc      origin,
                                    ClawtUsageDrainedFunc  done,
                                    gpointer               user_data,
                                    GDestroyNotify         destroy);

/*
 * clawt_usage_land_pending:
 * @self: a #ClawtUsage
 *
 * Lands, now and on the calling thread, every drain that has run on the
 * store writer and not landed yet, oldest first: its turns tagged, its
 * callback called.  For a stop: after clawt_store_writer_flush() every
 * drain has run, and after this every one has landed, so the ledger tags
 * they queue are flushed with the rest.  Call it on the thread the drains
 * were asked for on.
 */
void clawt_usage_land_pending(ClawtUsage *self);

/*
 * clawt_usage_is_primed:
 * Whether @agent_id's baseline has been established.  For tests: it is
 * how one shows the prime ran on the store writer and not on the caller
 * (VENTURE #416) -- a delayed writer leaves it FALSE until a flush.
 */
gboolean clawt_usage_is_primed(ClawtUsage  *self,
                               const gchar *agent_id);

/*
 * What an agent no longer in the fleet spent, and where it is read from: a
 * directory laid out as an agent's state directory is (clawt-usage-spent.c).
 */
typedef struct {
    gchar  *agent_id;
    gchar  *dir;
    gint64  last;      /* unix seconds of the last thing it paid for */
} ClawtUsageSpent;

void clawt_usage_spent_free(gpointer data);

/*
 * clawt_usage_spent_keep:
 * @daemon_dir: daemon.state_dir
 * @state_dir: the state directory of @agent_id, about to be removed
 *
 * Copies what @agent_id spent to where it outlives @state_dir; done
 * already, or nothing spent, is success.  Disk: never on the daemon's
 * context.
 */
gboolean clawt_usage_spent_keep(const gchar  *daemon_dir,
                                const gchar  *agent_id,
                                const gchar  *state_dir,
                                GError      **error);

/*
 * clawt_usage_spent_list:
 * @present: the state directories of the agents in the fleet, which the
 *   caller reads itself
 * @since: unix seconds; those that paid for nothing since are left out
 *
 * Every agent that is gone.  Disk: never on the daemon's context.
 *
 * Returns: (transfer full): #ClawtUsageSpent
 */
GPtrArray *clawt_usage_spent_list(const gchar *daemon_dir,
                                  GPtrArray   *present,
                                  gint64       since);

/* The same, each directory added to @state_dirs, which are the present. */
void clawt_usage_spent_append(const gchar *daemon_dir,
                              GPtrArray   *state_dirs,
                              gint64       since);

G_END_DECLS

/*
 * For tests only: @hook runs on the ledger's writer thread before each
 * queued tag is written, with the tag and @user_data, so a test can hold
 * the writer on a gate (VENTURE #728).  NULL removes it.
 */
void clawt_usage_ledger_set_write_hook(GFunc hook, gpointer user_data);
