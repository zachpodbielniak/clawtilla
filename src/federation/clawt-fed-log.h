/*
 * clawt-fed-log.h - Federation's record of what arrived, off the loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the library: not in <clawtilla.h>, not scanned into the GIR.
 *
 * Every envelope another fleet sends is acted on only once its nonce is
 * on disk, and the commit that puts it there ran on the daemon's main
 * context: a slow disk stopped every client, agent and timer, once for
 * each ping (VENTURE #938).  This is that write, and the audit's, on a
 * thread of their own.
 *
 * It has a file of its own, <state_dir>/federation/log.db.  SQLite has
 * one writer a file at a time, so a nonce held by the disk in
 * federation.db would have held the outbox and the holds, which the
 * daemon writes where it stands -- or, past their busy timeout, lost
 * them.
 *
 * One thread, in the order things were asked for: answers come back in
 * that order too, which is what keeps one fleet's envelopes in the order
 * they arrived.  Everything here is called on the context given to
 * clawt_fed_log_new(), and every callback runs there.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>

#include "federation/clawt-fed-store.h"

G_BEGIN_DECLS

typedef struct _ClawtFedLog ClawtFedLog;

/*
 * ClawtFedLogStored:
 * @stored: whether the nonce is committed
 * @user_data: what clawt_fed_log_nonce() was given
 */
typedef void (*ClawtFedLogStored)(gboolean stored,
                                  gpointer user_data);

/*
 * ClawtFedLogListed:
 * @entries: (transfer full): the audit's rows, newest first
 * @user_data: what clawt_fed_log_audit_list() was given
 */
typedef void (*ClawtFedLogListed)(JsonArray *entries,
                                  gpointer   user_data);

/*
 * clawt_fed_log_new:
 * @store: log.db, which only this may use from now on
 * @context: (nullable): where callbacks run; %NULL for the global default
 */
ClawtFedLog *clawt_fed_log_new(ClawtFedStore *store,
                               GMainContext  *context);

/*
 * clawt_fed_log_nonce:
 *
 * Commits one nonce, then says whether it did.  @stored is not called
 * once the log is closed: whoever closes it settles what was waiting.
 */
void clawt_fed_log_nonce(ClawtFedLog       *self,
                         const gchar       *fleet,
                         const gchar       *nonce,
                         gint64             time,
                         ClawtFedLogStored  stored,
                         gpointer           user_data);

/*
 * clawt_fed_log_audit:
 * @entry: `{time, direction, peer, kind, outcome, detail}`, copied
 *
 * One more row, written when its turn comes.  While the disk holds more
 * than CLAWT_FED_LOG_AUDIT_MAX of them, new ones are dropped and counted
 * in a warning: the audit is worth less than the daemon's memory.
 */
void clawt_fed_log_audit(ClawtFedLog *self,
                         JsonObject  *entry);

#define CLAWT_FED_LOG_AUDIT_MAX (4096)

/*
 * clawt_fed_log_audit_list:
 * @peer: (nullable): only this alias
 *
 * Reads the audit behind every row already asked for, so a reader sees
 * what was said before it asked.
 */
void clawt_fed_log_audit_list(ClawtFedLog       *self,
                              const gchar       *peer,
                              guint              limit,
                              ClawtFedLogListed  listed,
                              gpointer           user_data);

/*
 * clawt_fed_log_audit_list_wait:
 *
 * The same, waited for: for a caller with nobody to answer later.
 *
 * Returns: (transfer full): the rows
 */
JsonArray *clawt_fed_log_audit_list_wait(ClawtFedLog *self,
                                         const gchar *peer,
                                         guint        limit);

/*
 * clawt_fed_log_prune:
 * @audit_before: unix seconds; older rows go
 * @nonces_before: unix seconds; older nonces go
 */
void clawt_fed_log_prune(ClawtFedLog *self,
                         gint64       audit_before,
                         gint64       nonces_before);

/*
 * clawt_fed_log_close:
 * @self: (transfer full): the log
 * @wait_ms: the longest to wait for what is queued
 *
 * No callback runs after this.  What is queued is written first, for up
 * to @wait_ms: a disk that holds a write for longer keeps its thread and
 * its file, which are nobody else's, and not the caller.
 *
 * Returns: whether everything was written
 */
gboolean clawt_fed_log_close(ClawtFedLog *self,
                             guint        wait_ms);

G_END_DECLS
