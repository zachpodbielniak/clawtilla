/*
 * clawt-inbox-service.c - Every agent's inboxes, watched
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The pipeline, in the order it runs:
 *
 * 1. A push, a poll timer or a person asks for a poll.  The backend
 *    answers with what is new since the account's cursor.
 * 2. Each arrival goes through clawt_inbox_wake_decide() and into the
 *    store: recorded, ignored, or scheduled.  A wake-now is scheduled for
 *    now, so it takes the same path as a delayed one.
 * 3. The due pass takes every scheduled wake whose time has come, asks
 *    the backend whether each message is still unread, and folds what is
 *    into one notice per inbox, delivered through the daemon's function.
 *
 * Step 3 is the one that makes "read it before the deadline" work from
 * anywhere: it is the server's answer at the deadline that counts, not
 * anything clawtilla remembers.
 */

#include "clawtilla.h"
#include "inbox/clawt-inbox-service.h"

#include <string.h>

/* The shortest fallback poll anybody may ask for. */
#define MIN_POLL_SECONDS     (30)
/* When the hourly cap is spent, try again this much later. */
#define CAP_RETRY_SECONDS    (600)
/* When a delivery could not be queued, try again this much later. */
#define DELIVER_RETRY_SECONDS (300)
/* How long a settled row is kept. */
#define KEEP_DAYS            (30)

typedef struct {
	gint               ref_count;
	gchar             *agent_id;
	gchar             *label;
	ClawtInboxBackend *backend;
	ClawtInboxWake     wake;
	gint               delay_minutes;
	GStrv              priority_senders;
	GStrv              ignore_senders;
	guint              poll_seconds;
	guint              max_wakes_per_hour;

	GCancellable      *cancellable;
	gint64             next_poll_at;
	gboolean           polling;
	gboolean           poll_again;
	gboolean           removed;
	gchar             *last_error;
} Account;

struct _ClawtInboxService {
	GObject                parent_instance;
	ClawtInboxStore       *store;
	GMainContext          *context;
	ClawtInboxDeliverFunc  deliver;
	gpointer               deliver_data;

	GHashTable            *accounts;   /* "agent\x1flabel" -> Account */
	GSource               *tick;
	gboolean               started;
	guint                  due_running;
	gboolean               due_again;
	gint64                 next_prune;
};

G_DEFINE_FINAL_TYPE(ClawtInboxService, clawt_inbox_service, G_TYPE_OBJECT)

enum {
	SIGNAL_ACTIVITY,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void process_due(ClawtInboxService *self);

/* ── Accounts ────────────────────────────────────────────────────── */

static Account *
account_ref(
	Account *account
){
	g_atomic_int_inc(&account->ref_count);
	return account;
}

static void
account_unref(
	gpointer data
){
	Account *account = data;

	if (account == NULL || !g_atomic_int_dec_and_test(&account->ref_count))
		return;

	g_free(account->agent_id);
	g_free(account->label);
	g_clear_object(&account->backend);
	g_strfreev(account->priority_senders);
	g_strfreev(account->ignore_senders);
	g_clear_object(&account->cancellable);
	g_free(account->last_error);
	g_free(account);
}

static gchar *
account_key(
	const gchar *agent_id,
	const gchar *label
){
	return g_strconcat(agent_id, "\x1f", label, NULL);
}

static Account *
find_account(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
){
	g_autofree gchar *key = NULL;

	if (agent_id == NULL || label == NULL)
		return NULL;

	key = account_key(agent_id, label);
	return g_hash_table_lookup(self->accounts, key);
}

static void
rules_of(
	Account             *account,
	ClawtInboxWakeRules *rules
){
	rules->wake = account->wake;
	rules->delay_minutes = account->delay_minutes;
	rules->priority_senders = (const gchar *const *)account->priority_senders;
	rules->ignore_senders = (const gchar *const *)account->ignore_senders;
	rules->own_address = clawt_inbox_backend_get_address(account->backend);
}

/* Stops what the account has in flight; nothing it started reports. */
static void
account_retire(
	Account *account
){
	account->removed = TRUE;
	g_cancellable_cancel(account->cancellable);
	clawt_inbox_backend_unwatch(account->backend);
}

/* ── The GObject ─────────────────────────────────────────────────── */

static void
clawt_inbox_service_dispose(
	GObject *object
){
	ClawtInboxService *self = CLAWT_INBOX_SERVICE(object);

	clawt_inbox_service_stop(self);
	if (self->accounts != NULL) {
		GHashTableIter iter;
		gpointer value;

		g_hash_table_iter_init(&iter, self->accounts);
		while (g_hash_table_iter_next(&iter, NULL, &value))
			account_retire(value);
		g_clear_pointer(&self->accounts, g_hash_table_unref);
	}
	g_clear_object(&self->store);
	g_clear_pointer(&self->context, g_main_context_unref);

	G_OBJECT_CLASS(clawt_inbox_service_parent_class)->dispose(object);
}

static void
clawt_inbox_service_class_init(
	ClawtInboxServiceClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = clawt_inbox_service_dispose;

	/**
	 * ClawtInboxService::activity:
	 * @self: the service
	 * @agent_id: whose inbox
	 * @label: which inbox
	 * @kind: `arrived`, `woke` or `read`
	 * @count: how many messages
	 *
	 * Something happened a client should redraw for.  Published as both
	 * ends -- arrivals and the reads that settle them -- so no client's
	 * unread count can only go up.
	 */
	signals[SIGNAL_ACTIVITY] = g_signal_new("activity",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 4, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
		G_TYPE_UINT);
}

static void
clawt_inbox_service_init(
	ClawtInboxService *self
){
	self->accounts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                       account_unref);
}

ClawtInboxService *
clawt_inbox_service_new(
	ClawtInboxStore       *store,
	GMainContext          *context,
	ClawtInboxDeliverFunc  deliver,
	gpointer               user_data
){
	ClawtInboxService *self;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(store), NULL);
	g_return_val_if_fail(deliver != NULL, NULL);

	self = g_object_new(CLAWT_TYPE_INBOX_SERVICE, NULL);
	self->store = g_object_ref(store);
	self->context = context != NULL ? g_main_context_ref(context)
	                                : g_main_context_ref_thread_default();
	self->deliver = deliver;
	self->deliver_data = user_data;

	return self;
}

ClawtInboxStore *
clawt_inbox_service_get_store(
	ClawtInboxService *self
){
	g_return_val_if_fail(CLAWT_IS_INBOX_SERVICE(self), NULL);
	return self->store;
}

static void
emit_activity(
	ClawtInboxService *self,
	Account           *account,
	const gchar       *kind,
	guint              count
){
	g_signal_emit(self, signals[SIGNAL_ACTIVITY], 0, account->agent_id,
	              account->label, kind, count);
}

/* ── Push ────────────────────────────────────────────────────────── */

static void
on_push(
	gpointer data
){
	Account *account = data;
	ClawtInboxService *self;

	/*
	 * The push function is handed the account; the service is found
	 * through the qdata the account carries, which is set while the
	 * account is live and never outlives it.
	 */
	self = g_object_get_data(G_OBJECT(account->backend), "clawt-inbox-service");
	if (self == NULL || account->removed)
		return;

	clawt_inbox_service_poll_now(self, account->agent_id, account->label);
}

void
clawt_inbox_service_set_account(
	ClawtInboxService             *self,
	const ClawtInboxAccountConfig *config,
	ClawtInboxBackend             *backend
){
	Account *account;
	Account *old;

	g_return_if_fail(CLAWT_IS_INBOX_SERVICE(self));
	g_return_if_fail(config != NULL && config->agent_id != NULL &&
	                 config->label != NULL);
	g_return_if_fail(CLAWT_IS_INBOX_BACKEND(backend));

	old = find_account(self, config->agent_id, config->label);
	if (old != NULL)
		account_retire(old);

	account = g_new0(Account, 1);
	account->ref_count = 1;
	account->agent_id = g_strdup(config->agent_id);
	account->label = g_strdup(config->label);
	account->backend = g_object_ref(backend);
	account->wake = config->rules.wake;
	account->delay_minutes = config->rules.delay_minutes;
	account->priority_senders = g_strdupv((GStrv)config->rules.priority_senders);
	account->ignore_senders = g_strdupv((GStrv)config->rules.ignore_senders);
	account->poll_seconds = MAX(config->poll_seconds, MIN_POLL_SECONDS);
	account->max_wakes_per_hour = config->max_wakes_per_hour;
	account->cancellable = g_cancellable_new();
	/* the first poll is the first tick's, never this call's */
	account->next_poll_at = 0;

	/*
	 * The backend points back at the service, so a push -- which only
	 * knows its account -- can find it.  Weak on purpose: the service
	 * clears it when it lets the account go.
	 */
	g_object_set_data(G_OBJECT(backend), "clawt-inbox-service", self);

	g_hash_table_replace(self->accounts,
	                     account_key(config->agent_id, config->label), account);

	if (self->started) {
		g_main_context_push_thread_default(self->context);
		clawt_inbox_backend_watch(backend, on_push, account);
		g_main_context_pop_thread_default(self->context);
	}
}

void
clawt_inbox_service_remove_account(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
){
	Account *account;
	g_autofree gchar *key = NULL;

	g_return_if_fail(CLAWT_IS_INBOX_SERVICE(self));

	account = find_account(self, agent_id, label);
	if (account == NULL)
		return;

	account_retire(account);
	g_object_set_data(G_OBJECT(account->backend), "clawt-inbox-service", NULL);
	key = account_key(agent_id, label);
	g_hash_table_remove(self->accounts, key);
}

void
clawt_inbox_service_keep_accounts(
	ClawtInboxService *self,
	GHashTable        *keys
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	g_return_if_fail(CLAWT_IS_INBOX_SERVICE(self));

	g_hash_table_iter_init(&iter, self->accounts);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		Account *account = value;

		if (keys != NULL && g_hash_table_contains(keys, key))
			continue;
		account_retire(account);
		g_object_set_data(G_OBJECT(account->backend), "clawt-inbox-service",
		                  NULL);
		g_hash_table_iter_remove(&iter);
	}
}

ClawtInboxBackend *
clawt_inbox_service_get_backend(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
){
	Account *account;

	g_return_val_if_fail(CLAWT_IS_INBOX_SERVICE(self), NULL);

	account = find_account(self, agent_id, label);
	return account != NULL ? account->backend : NULL;
}

GPtrArray *
clawt_inbox_service_labels_for(
	ClawtInboxService *self,
	const gchar       *agent_id
){
	GPtrArray *labels = g_ptr_array_new_with_free_func(g_free);
	GHashTableIter iter;
	gpointer value;

	g_return_val_if_fail(CLAWT_IS_INBOX_SERVICE(self), labels);

	g_hash_table_iter_init(&iter, self->accounts);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		Account *account = value;

		if (g_strcmp0(account->agent_id, agent_id) == 0)
			g_ptr_array_add(labels, g_strdup(account->label));
	}
	g_ptr_array_sort_values(labels, (GCompareFunc)g_strcmp0);

	return labels;
}

gboolean
clawt_inbox_service_is_streaming(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
){
	Account *account;

	g_return_val_if_fail(CLAWT_IS_INBOX_SERVICE(self), FALSE);

	account = find_account(self, agent_id, label);
	return account != NULL && clawt_inbox_backend_is_streaming(account->backend);
}

gchar *
clawt_inbox_service_last_error(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
){
	Account *account;

	g_return_val_if_fail(CLAWT_IS_INBOX_SERVICE(self), NULL);

	account = find_account(self, agent_id, label);
	return account != NULL ? g_strdup(account->last_error) : NULL;
}

/* ── Polling ─────────────────────────────────────────────────────── */

typedef struct {
	ClawtInboxService *service;
	Account           *account;
} PollCall;

static void start_poll(ClawtInboxService *self, Account *account);

static void
on_polled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	PollCall *call = data;
	ClawtInboxService *self = call->service;
	Account *account = call->account;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) arrivals = NULL;
	g_autofree gchar *cursor = NULL;
	ClawtInboxWakeRules rules;
	guint recorded = 0;
	guint now_due = 0;
	gboolean stored_all = FALSE;
	guint i;

	arrivals = clawt_inbox_backend_poll_finish(CLAWT_INBOX_BACKEND(source),
	                                           result, &cursor, &error);
	account->polling = FALSE;

	if (account->removed || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		goto out;

	if (arrivals == NULL) {
		/* one warning per change of reason, not one per poll */
		if (g_strcmp0(account->last_error, error->message) != 0)
			g_warning("inbox: %s/%s: polling %s failed: %s", account->agent_id,
			          account->label,
			          clawt_inbox_backend_get_service(account->backend),
			          error->message);
		g_free(account->last_error);
		account->last_error = g_strdup(error->message);
		goto out;
	}
	g_clear_pointer(&account->last_error, g_free);

	rules_of(account, &rules);
	stored_all = TRUE;
	for (i = 0; i < arrivals->len; i++) {
		ClawtInboxMessage *message = g_ptr_array_index(arrivals, i);
		gint64 wake_at = 0;
		ClawtInboxVerdict verdict = clawt_inbox_wake_decide(&rules, message,
		                                                    &wake_at);
		ClawtInboxState state = CLAWT_INBOX_STATE_RECORDED;
		gboolean inserted = FALSE;
		g_autoptr(GError) store_error = NULL;

		switch (verdict) {
		case CLAWT_INBOX_VERDICT_IGNORE:
			state = CLAWT_INBOX_STATE_IGNORED;
			break;
		case CLAWT_INBOX_VERDICT_RECORD:
			state = CLAWT_INBOX_STATE_RECORDED;
			break;
		case CLAWT_INBOX_VERDICT_WAKE_NOW:
			/* the due pass is the one delivery path: due now */
			state = CLAWT_INBOX_STATE_SCHEDULED;
			wake_at = g_get_real_time();
			break;
		case CLAWT_INBOX_VERDICT_SCHEDULE:
			state = CLAWT_INBOX_STATE_SCHEDULED;
			break;
		}

		if (!clawt_inbox_store_record(self->store, account->agent_id,
		                              account->label, message, state, wake_at,
		                              &inserted, &store_error)) {
			g_warning("inbox: %s/%s: %s", account->agent_id, account->label,
			          store_error->message);
			stored_all = FALSE;
			continue;
		}
		if (!inserted || verdict == CLAWT_INBOX_VERDICT_IGNORE)
			continue;

		recorded++;
		if (verdict == CLAWT_INBOX_VERDICT_WAKE_NOW)
			now_due++;
	}

	/*
	 * The cursor is kept only after every arrival is in the store: a
	 * daemon stopped half-way polls the same messages again, and the
	 * store's dedupe makes that harmless.  So is one whose arrival the
	 * store refused -- a busy file, a full disk.  The loop went on past
	 * the refusal and the cursor moved anyway, past a message that was
	 * then never polled again (VENTURE #756).  The rest are kept; the
	 * next poll brings them back too, and the dedupe skips them.
	 */
	if (cursor != NULL && stored_all)
		clawt_inbox_store_set_cursor(self->store, account->agent_id,
		                             account->label, cursor);

	if (recorded > 0)
		emit_activity(self, account, "arrived", recorded);
	if (now_due > 0)
		process_due(self);

out:
	if (!account->removed && account->poll_again) {
		account->poll_again = FALSE;
		start_poll(self, account);
	}
	account_unref(account);
	g_object_unref(self);
	g_free(call);
}

static void
start_poll(
	ClawtInboxService *self,
	Account           *account
){
	PollCall *call;
	g_autofree gchar *cursor = NULL;

	if (account->removed)
		return;
	if (account->polling) {
		account->poll_again = TRUE;
		return;
	}

	account->polling = TRUE;
	account->next_poll_at = g_get_real_time() +
	                        (gint64)account->poll_seconds * G_USEC_PER_SEC;

	call = g_new0(PollCall, 1);
	call->service = g_object_ref(self);
	call->account = account_ref(account);

	cursor = clawt_inbox_store_get_cursor(self->store, account->agent_id,
	                                      account->label);

	g_main_context_push_thread_default(self->context);
	clawt_inbox_backend_poll_async(account->backend, cursor,
	                               account->cancellable, on_polled, call);
	g_main_context_pop_thread_default(self->context);
}

void
clawt_inbox_service_poll_now(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label
){
	Account *account;

	g_return_if_fail(CLAWT_IS_INBOX_SERVICE(self));

	account = find_account(self, agent_id, label);
	if (account != NULL)
		start_poll(self, account);
}

/* ── Due wakes ───────────────────────────────────────────────────── */

/* One inbox's due wakes, checked together and delivered as one. */
typedef struct {
	ClawtInboxService *service;
	Account           *account;
	GPtrArray         *dues;        /* ClawtInboxDue, owned */
	guint              pending;
	GPtrArray         *wake;        /* ClawtInboxMessage, still unread */
	GPtrArray         *wake_ids;    /* gchar *, parallel to the deliveries */
	guint              unconfirmed;
} Batch;

typedef struct {
	Batch         *batch;
	ClawtInboxDue *due;     /* borrowed from batch->dues */
} Check;

static void
batch_free(
	Batch *batch
){
	g_clear_pointer(&batch->dues, g_ptr_array_unref);
	g_clear_pointer(&batch->wake, g_ptr_array_unref);
	g_clear_pointer(&batch->wake_ids, g_ptr_array_unref);
	account_unref(batch->account);
	g_object_unref(batch->service);
	g_free(batch);
}

/* Puts every message of the batch's wake list back for @seconds. */
static void
batch_defer(
	Batch *batch,
	guint  seconds
){
	ClawtInboxService *self = batch->service;
	gint64 at = g_get_real_time() + (gint64)seconds * G_USEC_PER_SEC;
	guint i;

	for (i = 0; i < batch->wake_ids->len; i++)
		clawt_inbox_store_defer(self->store, batch->account->agent_id,
		                        batch->account->label,
		                        g_ptr_array_index(batch->wake_ids, i), at, NULL);
}

static gint
by_arrival(
	gconstpointer a,
	gconstpointer b
){
	gint64 x = clawt_inbox_message_get_received_at(*(ClawtInboxMessage *const *)a);
	gint64 y = clawt_inbox_message_get_received_at(*(ClawtInboxMessage *const *)b);

	return x < y ? -1 : x > y ? 1 : 0;
}

/* Every message checked: wake for what is still unread, as one notice. */
static void
batch_finish(
	Batch *batch
){
	ClawtInboxService *self = batch->service;
	Account *account = batch->account;
	g_autoptr(GPtrArray) listed = NULL;
	g_autofree gchar *notice = NULL;
	gint64 now = g_get_real_time();
	guint more;
	guint i;

	if (account->removed || batch->wake->len == 0)
		goto done;

	/* the hourly cap: a flood waits, and arrives later as one notice */
	if (account->max_wakes_per_hour > 0 &&
	    clawt_inbox_store_wakes_since(self->store, account->agent_id,
	                                  account->label,
	                                  now - (gint64)3600 * G_USEC_PER_SEC) >=
	    account->max_wakes_per_hour) {
		batch_defer(batch, CAP_RETRY_SECONDS);
		goto done;
	}

	g_ptr_array_sort(batch->wake, by_arrival);
	listed = g_ptr_array_new();
	for (i = 0; i < batch->wake->len && i < CLAWT_INBOX_NOTICE_MAX; i++)
		g_ptr_array_add(listed, g_ptr_array_index(batch->wake, i));
	more = batch->wake->len - listed->len;

	notice = clawt_inbox_wake_notice(account->label,
	                                 clawt_inbox_backend_get_address(account->backend),
	                                 listed, more, batch->unconfirmed);

	if (!self->deliver(account->agent_id, account->label, notice,
	                   self->deliver_data)) {
		batch_defer(batch, DELIVER_RETRY_SECONDS);
		goto done;
	}

	for (i = 0; i < batch->wake_ids->len; i++)
		clawt_inbox_store_set_state(self->store, account->agent_id,
		                            account->label,
		                            g_ptr_array_index(batch->wake_ids, i),
		                            CLAWT_INBOX_STATE_WOKEN, NULL);
	clawt_inbox_store_note_wake(self->store, account->agent_id, account->label,
	                            now);
	emit_activity(self, account, "woke", batch->wake->len);

done:
	self->due_running--;
	if (self->due_running == 0 && self->due_again) {
		self->due_again = FALSE;
		process_due(self);
	}
	batch_free(batch);
}

static void
check_done(
	Check *check
){
	Batch *batch = check->batch;

	g_free(check);
	if (--batch->pending == 0)
		batch_finish(batch);
}

static void
on_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Check *check = data;
	Batch *batch = check->batch;
	ClawtInboxService *self = batch->service;
	Account *account = batch->account;
	ClawtInboxDue *due = check->due;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtInboxMessage) message = NULL;
	ClawtInboxState state = CLAWT_INBOX_STATE_DUE;

	message = clawt_inbox_backend_get_finish(CLAWT_INBOX_BACKEND(source), result,
	                                         &error);

	if (account->removed || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		check_done(check);
		return;
	}

	/*
	 * The agent may have read it through a tool while the check was in
	 * flight; the store knows that even if the server's answer is older.
	 */
	if (clawt_inbox_store_get_state(self->store, account->agent_id,
	                                account->label, due->message_id, &state) &&
	    state != CLAWT_INBOX_STATE_DUE) {
		check_done(check);
		return;
	}

	if (message != NULL) {
		if (clawt_inbox_message_get_unread(message)) {
			g_ptr_array_add(batch->wake, g_steal_pointer(&message));
			g_ptr_array_add(batch->wake_ids, g_strdup(due->message_id));
		} else {
			clawt_inbox_store_set_state(self->store, account->agent_id,
			                            account->label, due->message_id,
			                            CLAWT_INBOX_STATE_SUPPRESSED, NULL);
		}
		check_done(check);
		return;
	}

	/* "it is gone" is an answer: a deleted message wakes nobody */
	if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND)) {
		clawt_inbox_store_set_state(self->store, account->agent_id,
		                            account->label, due->message_id,
		                            CLAWT_INBOX_STATE_SUPPRESSED, NULL);
		check_done(check);
		return;
	}

	/*
	 * "It did not say" is not "read".  Ask again later, with a growing
	 * gap; after the last attempt wake anyway, from what the store
	 * remembers, and say the read state was not confirmed.
	 */
	if (due->attempts + 1 < CLAWT_INBOX_CHECK_ATTEMPTS) {
		gint64 next = g_get_real_time() +
		              (gint64)(60 << due->attempts) * G_USEC_PER_SEC;

		clawt_inbox_store_retry(self->store, account->agent_id, account->label,
		                        due->message_id, next, NULL);
	} else {
		ClawtInboxMessage *remembered = clawt_inbox_store_get_message(
			self->store, account->agent_id, account->label, due->message_id);

		if (remembered == NULL)
			remembered = clawt_inbox_message_new(due->message_id);
		g_ptr_array_add(batch->wake, remembered);
		g_ptr_array_add(batch->wake_ids, g_strdup(due->message_id));
		batch->unconfirmed++;
	}
	check_done(check);
}

static void
process_due(
	ClawtInboxService *self
){
	g_autoptr(GPtrArray) due = NULL;
	g_autoptr(GHashTable) batches = NULL;
	GHashTableIter iter;
	gpointer value;
	guint i;

	/* one pass at a time; a pass asked for meanwhile runs after */
	if (self->due_running > 0) {
		self->due_again = TRUE;
		return;
	}

	due = clawt_inbox_store_take_due(self->store, g_get_real_time());
	if (due->len == 0)
		return;

	batches = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (i = 0; i < due->len; i++) {
		ClawtInboxDue *row = g_ptr_array_index(due, i);
		Account *account = find_account(self, row->agent_id, row->label);
		g_autofree gchar *key = NULL;
		Batch *batch;

		/*
		 * An inbox no longer configured keeps its due rows due: put it
		 * back and its wakes are still owed.  Deferred, so the pass does
		 * not spin on them.
		 */
		if (account == NULL) {
			clawt_inbox_store_defer(self->store, row->agent_id, row->label,
			                        row->message_id,
			                        g_get_real_time() +
			                        (gint64)CAP_RETRY_SECONDS * G_USEC_PER_SEC,
			                        NULL);
			continue;
		}

		key = account_key(row->agent_id, row->label);
		batch = g_hash_table_lookup(batches, key);
		if (batch == NULL) {
			batch = g_new0(Batch, 1);
			batch->service = g_object_ref(self);
			batch->account = account_ref(account);
			batch->dues = g_ptr_array_new_with_free_func(
				(GDestroyNotify)clawt_inbox_due_free);
			batch->wake = g_ptr_array_new_with_free_func(
				(GDestroyNotify)clawt_inbox_message_unref);
			batch->wake_ids = g_ptr_array_new_with_free_func(g_free);
			g_hash_table_insert(batches, account_key(row->agent_id, row->label),
			                    batch);
		}

		/* the batch owns the row from here */
		g_ptr_array_add(batch->dues, row);
		due->pdata[i] = NULL;
	}

	/* every batch is counted before any check can finish one */
	self->due_running += g_hash_table_size(batches);

	g_hash_table_iter_init(&iter, batches);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		Batch *batch = value;
		guint j;

		batch->pending = batch->dues->len;
		g_main_context_push_thread_default(self->context);
		for (j = 0; j < batch->dues->len; j++) {
			Check *check = g_new0(Check, 1);

			check->batch = batch;
			check->due = g_ptr_array_index(batch->dues, j);
			clawt_inbox_backend_get_async(batch->account->backend,
			                              check->due->message_id,
			                              batch->account->cancellable,
			                              on_checked, check);
		}
		g_main_context_pop_thread_default(self->context);
	}
}

/* ── The tick ────────────────────────────────────────────────────── */

void
clawt_inbox_service_tick(
	ClawtInboxService *self
){
	GHashTableIter iter;
	gpointer value;
	gint64 now = g_get_real_time();
	g_autoptr(GPtrArray) due = g_ptr_array_new_with_free_func(account_unref);
	guint i;

	g_return_if_fail(CLAWT_IS_INBOX_SERVICE(self));

	/* collected first: a poll that fails at once must not edit the table */
	g_hash_table_iter_init(&iter, self->accounts);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		Account *account = value;

		if (!account->polling &&
		    clawt_clock_is_due(now, account->next_poll_at,
		                       (gint64)account->poll_seconds *
		                       G_USEC_PER_SEC))
			g_ptr_array_add(due, account_ref(account));
	}
	for (i = 0; i < due->len; i++)
		start_poll(self, g_ptr_array_index(due, i));

	process_due(self);

	if (clawt_clock_is_due(now, self->next_prune,
	                       (gint64)24 * 3600 * G_USEC_PER_SEC)) {
		clawt_inbox_store_prune(self->store,
		                        now - (gint64)KEEP_DAYS * 24 * 3600 * G_USEC_PER_SEC);
		self->next_prune = now + (gint64)24 * 3600 * G_USEC_PER_SEC;
	}
}

static gboolean
on_tick(
	gpointer data
){
	clawt_inbox_service_tick(CLAWT_INBOX_SERVICE(data));
	return G_SOURCE_CONTINUE;
}

void
clawt_inbox_service_start(
	ClawtInboxService *self
){
	GHashTableIter iter;
	gpointer value;

	g_return_if_fail(CLAWT_IS_INBOX_SERVICE(self));

	if (self->started)
		return;
	self->started = TRUE;

	/* the tick on the service's own context, named where it is attached */
	self->tick = g_timeout_source_new_seconds(CLAWT_INBOX_TICK_SECONDS);
	g_source_set_callback(self->tick, on_tick, self, NULL);
	g_source_attach(self->tick, self->context);

	g_main_context_push_thread_default(self->context);
	g_hash_table_iter_init(&iter, self->accounts);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		Account *account = value;

		clawt_inbox_backend_watch(account->backend, on_push, account);
	}
	g_main_context_pop_thread_default(self->context);
}

void
clawt_inbox_service_stop(
	ClawtInboxService *self
){
	GHashTableIter iter;
	gpointer value;

	g_return_if_fail(CLAWT_IS_INBOX_SERVICE(self));

	if (!self->started)
		return;
	self->started = FALSE;

	if (self->tick != NULL) {
		g_source_destroy(self->tick);
		g_clear_pointer(&self->tick, g_source_unref);
	}

	g_hash_table_iter_init(&iter, self->accounts);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		Account *account = value;

		clawt_inbox_backend_unwatch(account->backend);
		g_cancellable_cancel(account->cancellable);
		/* a fresh one, so a restart of the service can poll again */
		g_clear_object(&account->cancellable);
		account->cancellable = g_cancellable_new();
	}
}

gboolean
clawt_inbox_service_is_busy(
	ClawtInboxService *self
){
	GHashTableIter iter;
	gpointer value;

	g_return_val_if_fail(CLAWT_IS_INBOX_SERVICE(self), FALSE);

	if (self->due_running > 0)
		return TRUE;

	g_hash_table_iter_init(&iter, self->accounts);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		if (((Account *)value)->polling)
			return TRUE;
	}

	return FALSE;
}

void
clawt_inbox_service_note_read(
	ClawtInboxService *self,
	const gchar       *agent_id,
	const gchar       *label,
	const gchar       *message_id
){
	Account *account;

	g_return_if_fail(CLAWT_IS_INBOX_SERVICE(self));

	clawt_inbox_store_mark_read(self->store, agent_id, label, message_id, NULL);

	account = find_account(self, agent_id, label);
	if (account != NULL)
		emit_activity(self, account, "read", 1);
}
