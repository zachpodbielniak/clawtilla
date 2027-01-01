/*
 * daemon-mailbox.c - The client surface: mailbox.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "mailbox/clawt-mailbox-private.h"

JsonNode *
clawt_daemon_handle_mailbox(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;

    builder = json_builder_new();
    *handled = TRUE;

    /* ── mailboxes ── */
    if (g_strcmp0(kind, "mailbox.list") == 0 ||
        g_strcmp0(kind, "mailbox.dead") == 0) {
        ClawtMailbox *mailbox = clawt_daemon_mailbox_for(self, payload,
                                                         &error);
        g_autoptr(GPtrArray) items = NULL;
        guint i;

        if (mailbox == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        if (g_strcmp0(kind, "mailbox.dead") == 0) {
            items = clawt_mailbox_dead_letters(mailbox);
        } else {
            ClawtMailboxFilter filter = { CLAWT_MAILBOX_PENDING, 50, TRUE };

            filter.limit = (guint)clawt_ipc_payload_int(payload, "limit", 50);
            items = clawt_mailbox_list(mailbox, &filter);
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "items");
        json_builder_begin_array(builder);

        for (i = 0; i < items->len; i++)
            clawt_daemon_add_mailbox_item(builder,
                                          g_ptr_array_index(items, i));

        json_builder_end_array(builder);
        if (g_strcmp0(kind, "mailbox.list") == 0) {
            JsonNode *steers = json_node_new(JSON_NODE_ARRAY);

            json_node_take_array(steers, self->steers != NULL
                ? clawt_steer_queue_snapshot(self->steers,
                    clawt_ipc_payload_string(payload, "agent"))
                : json_array_new());
            json_builder_set_member_name(builder, "follow_ups");
            json_builder_add_value(builder, steers);
        }
        json_builder_set_member_name(builder, "depth");
        json_builder_add_int_value(builder, clawt_mailbox_depth(mailbox));
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "mailbox.ack") == 0 ||
        g_strcmp0(kind, "mailbox.requeue") == 0) {
        ClawtMailbox *mailbox = clawt_daemon_mailbox_for(self, payload,
                                                         &error);
        const gchar *item_id = clawt_ipc_payload_string(payload, "item");
        gboolean ok;

        if (mailbox == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        if (item_id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which message?");

        /*
         * This is the operator, acknowledging what a list showed them --
         * and a list shows what is waiting and what is dead, never what is
         * leased.  Asked for a lease as an agent is, the button beside
         * every one of those could only be refused.
         */
        ok = (g_strcmp0(kind, "mailbox.ack") == 0)
             ? clawt_mailbox_discard(mailbox, item_id, &error)
             : clawt_mailbox_requeue(mailbox, item_id, &error);

        if (!ok)
            return clawt_ipc_error_new(request, error->code, error->message);

        return clawt_ipc_response_new(request, NULL);
    }

    if (g_strcmp0(kind, "mailbox.purge") == 0) {
        ClawtMailbox *mailbox = clawt_daemon_mailbox_for(self, payload,
                                                         &error);

        if (mailbox == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "purged");
		/* Through the router, which tells whoever wrote what goes. */
		json_builder_add_int_value(builder, self->router != NULL
			? clawt_mailbox_router_purge_expired(self->router, mailbox)
			: clawt_mailbox_purge_expired(mailbox));
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    *handled = FALSE;
    return NULL;
}
