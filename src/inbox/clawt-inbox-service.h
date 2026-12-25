/*
 * clawt-inbox-service.h - Every agent's inboxes, watched
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * One service per daemon.  It holds an account per (agent, label),
 * keeps each one's push stream open, polls each as a fallback, decides
 * what every arrival does with clawt_inbox_wake_decide(), and runs the
 * tick that turns a due wake into a delivery -- after asking the mail
 * service whether the message is still unread, because a read anywhere
 * (the agent's own tool, a person in webmail) is what cancels a wake.
 *
 * It knows nothing of mailboxes, rooms or agents: the daemon hands it a
 * delivery function, which is the only way anything here reaches a
 * model.
 */

#ifndef CLAWT_INBOX_SERVICE_H
#define CLAWT_INBOX_SERVICE_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "inbox/clawt-inbox.h"
#include "inbox/clawt-inbox-backend.h"
#include "inbox/clawt-inbox-store.h"

G_BEGIN_DECLS

/**
 * CLAWT_INBOX_TICK_SECONDS:
 *
 * How often due wakes are looked for and polls started.  The wake delay
 * is in minutes, so fifteen seconds of lateness is invisible.
 */
#define CLAWT_INBOX_TICK_SECONDS (15)

/**
 * CLAWT_INBOX_NOTICE_MAX:
 *
 * The most messages one wake notice lists; the rest are counted.
 */
#define CLAWT_INBOX_NOTICE_MAX (10)

/**
 * CLAWT_INBOX_CHECK_ATTEMPTS:
 *
 * How many times a due wake asks the mail service whether the message is
 * still unread before it wakes the agent anyway, saying it could not
 * confirm.  A service that is down for an hour must not swallow the mail
 * that arrived just before.
 */
#define CLAWT_INBOX_CHECK_ATTEMPTS (3)

/**
 * ClawtInboxDeliverFunc:
 * @agent_id: whose inbox
 * @label: which inbox
 * @body: the wake notice, from clawt_inbox_wake_notice()
 * @user_data: as given to clawt_inbox_service_new()
 *
 * Delivers one wake.  The daemon routes it into the agent's mailbox.
 *
 * Returns: %TRUE when it was queued; %FALSE leaves the wake to be tried
 *   again
 */
typedef gboolean (*ClawtInboxDeliverFunc)(const gchar *agent_id,
                                          const gchar *label,
                                          const gchar *body,
                                          gpointer     user_data);

/**
 * ClawtInboxAccountConfig:
 * @agent_id: the agent
 * @label: the inbox's label (already a slug)
 * @rules: the wake rules; the strings are copied
 * @poll_seconds: the fallback poll's interval
 * @max_wakes_per_hour: the hourly cap, 0 for none
 *
 * What the daemon knows about one inbox when it hands it over.
 *
 * Since: 0.79.0
 */
typedef struct {
	const gchar         *agent_id;
	const gchar         *label;
	ClawtInboxWakeRules  rules;
	guint                poll_seconds;
	guint                max_wakes_per_hour;
} ClawtInboxAccountConfig;

#define CLAWT_TYPE_INBOX_SERVICE (clawt_inbox_service_get_type())

G_DECLARE_FINAL_TYPE(ClawtInboxService, clawt_inbox_service, CLAWT,
                     INBOX_SERVICE, GObject)

/**
 * clawt_inbox_service_new:
 * @store: where arrivals and wakes are kept
 * @context: (nullable): the context timers and replies run on; %NULL is
 *   the thread-default now
 * @deliver: (scope forever): delivers a wake
 * @user_data: for @deliver
 *
 * Returns: (transfer full): the service, stopped
 */
ClawtInboxService *
clawt_inbox_service_new(
	ClawtInboxStore       *store,
	GMainContext          *context,
	ClawtInboxDeliverFunc  deliver,
	gpointer               user_data
);

/**
 * clawt_inbox_service_get_store:
 * @self: a #ClawtInboxService
 *
 * Returns: (transfer none): the store
 */
ClawtInboxStore *
clawt_inbox_service_get_store(
	ClawtInboxService *self
);

/**
 * clawt_inbox_service_set_account:
 * @self: a #ClawtInboxService
 * @config: the account; read before this returns
 * @backend: (transfer none): the service it lives on
 *
 * Adds an inbox, or replaces one with the same agent and label.  A
 * replaced inbox keeps its cursor and its scheduled wakes, which are in
 * the store, not here; only the push stream is reopened.
 */
void
clawt_inbox_service_set_account(
	ClawtInboxService             *self,
	const ClawtInboxAccountConfig *config,
	ClawtInboxBackend             *backend
);

/**
 * clawt_inbox_service_remove_account:
 * @self: a #ClawtInboxService
 * @agent_id: the agent
 * @label: the inbox
 *
 * Stops watching an inbox.  Its rows stay in the store -- a removed
 * integration put back keeps its schedule -- until another mailbox takes
 * the label (clawt_inbox_store_set_source()) or clawt_inbox_store_forget().
 */
void
clawt_inbox_service_remove_account(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
);

/**
 * clawt_inbox_service_keep_accounts:
 * @self: a #ClawtInboxService
 * @keys: (element-type utf8 gpointer): `agent \x1f label` for every inbox that
 *   should stay
 *
 * Removes every account not named, after a configuration reload.
 */
void
clawt_inbox_service_keep_accounts(
	ClawtInboxService *self,
	GHashTable        *keys
);

/**
 * clawt_inbox_service_get_backend:
 * @self: a #ClawtInboxService
 * @agent_id: the agent
 * @label: the inbox
 *
 * Returns: (transfer none) (nullable): the inbox's backend
 */
ClawtInboxBackend *
clawt_inbox_service_get_backend(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
);

/**
 * clawt_inbox_service_labels_for:
 * @self: a #ClawtInboxService
 * @agent_id: the agent
 *
 * Returns: (transfer full) (element-type utf8): the agent's inbox labels,
 *   sorted
 */
GPtrArray *
clawt_inbox_service_labels_for(
	ClawtInboxService *self,
	const gchar       *agent_id
);

/**
 * clawt_inbox_service_start:
 * @self: a #ClawtInboxService
 *
 * Starts the tick and every account's push stream.  The first poll of
 * each account happens on the first tick, never inside this call.
 */
void
clawt_inbox_service_start(
	ClawtInboxService *self
);

/**
 * clawt_inbox_service_stop:
 * @self: a #ClawtInboxService
 *
 * Stops the tick, closes every stream and cancels requests in flight.
 */
void
clawt_inbox_service_stop(
	ClawtInboxService *self
);

/**
 * clawt_inbox_service_tick:
 * @self: a #ClawtInboxService
 *
 * One pass: starts the polls that are due and checks the wakes that are.
 * The timer calls it; a test calls it directly.
 */
void
clawt_inbox_service_tick(
	ClawtInboxService *self
);

/**
 * clawt_inbox_service_poll_now:
 * @self: a #ClawtInboxService
 * @agent_id: the agent
 * @label: the inbox
 *
 * Polls one inbox at once (a push arrived, or a person pressed Check).
 * A poll already in flight is followed by one more, never two at once.
 */
void
clawt_inbox_service_poll_now(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
);

/**
 * clawt_inbox_service_is_busy:
 * @self: a #ClawtInboxService
 *
 * Returns: whether any poll or wake check is in flight -- what a test
 *   waits on
 */
gboolean
clawt_inbox_service_is_busy(
	ClawtInboxService *self
);

/**
 * clawt_inbox_service_note_read:
 * @self: a #ClawtInboxService
 * @agent_id: the agent
 * @label: the inbox
 * @message_id: the message
 *
 * The agent read it through a tool (which also marked it read on the
 * service): any wake still waiting for it is cancelled.
 */
void
clawt_inbox_service_note_read(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label,
	const gchar       *message_id
);

/**
 * clawt_inbox_service_is_streaming:
 * @self: a #ClawtInboxService
 * @agent_id: the agent
 * @label: the inbox
 *
 * Returns: whether the inbox's push stream is open now
 */
gboolean
clawt_inbox_service_is_streaming(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
);

/**
 * clawt_inbox_service_last_error:
 * @self: a #ClawtInboxService
 * @agent_id: the agent
 * @label: the inbox
 *
 * Returns: (transfer full) (nullable): why the last poll failed, or
 *   %NULL when it worked
 */
gchar *
clawt_inbox_service_last_error(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
);

G_END_DECLS

#endif /* CLAWT_INBOX_SERVICE_H */
