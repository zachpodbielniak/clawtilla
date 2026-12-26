/*
 * lrg-calls.c - The calls that are on, under the header
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * As in the web client: no call is held here, but one that is on is said,
 * its session can be read as it is written, and it can be hung up.
 */

#include "clawt-lrg.h"

typedef struct {
    ClawtLrgApp *app;
    gchar       *call;
    gchar       *ring;
    gchar       *agent;
    gchar       *room;
    gchar       *sid;
    gchar       *name;
} CallLine;

static void
call_line_free(gpointer data, GClosure *closure)
{
    CallLine *line = data;

    (void)closure;

    g_free(line->call);
    g_free(line->ring);
    g_free(line->agent);
    g_free(line->room);
    g_free(line->sid);
    g_free(line->name);
    g_free(line);
}

static CallLine *
call_line_new(ClawtLrgApp *app, JsonObject *call)
{
    CallLine *line = g_new0(CallLine, 1);

    line->app = app;
    line->call = g_strdup(clawt_ipc_payload_string(call, "call"));
    line->ring = g_strdup(clawt_ipc_payload_string(call, "ring"));
    line->agent = g_strdup(clawt_ipc_payload_string(call, "agent"));
    line->room = g_strdup(clawt_ipc_payload_string(call, "room"));
    line->sid = g_strdup(clawt_ipc_payload_string(call, "sid"));
    line->name = g_strdup(clawt_ipc_payload_string(call, "session"));
    return line;
}

static void
on_call_read(LrgButton *button, gpointer user_data)
{
    CallLine *line = user_data;

    (void)button;

    clawt_lrg_select_agent(line->app, line->agent);
    clawt_lrg_show_page(line->app, CLAWT_PAGE_CHAT);
    clawt_lrg_chat_open_session(line->app, line->room, line->sid,
                                line->name);
}

/* A refusal is a toast, as clawt_lrg_request() does by itself. */
static void
on_call_hang_up(LrgButton *button, gpointer user_data)
{
    CallLine *line = user_data;

    (void)button;

    clawt_lrg_request(line->app, "call.hangup",
                      clawt_ipc_payload_new("call", line->call, NULL),
                      CLAWT_LRG_REQUEST_NONE, NULL, NULL, NULL);
}

static void
on_ring_decline(LrgButton *button, gpointer user_data)
{
    CallLine *line = user_data;

    (void)button;

    clawt_lrg_request(line->app, "call.decline",
                      clawt_ipc_payload_new("ring", line->ring, NULL),
                      CLAWT_LRG_REQUEST_NONE, NULL, NULL, NULL);
}

static LrgWidget *
call_button(ClawtLrgApp *app, JsonObject *call, const gchar *label,
            const gchar *style, GCallback clicked)
{
    LrgWidget *button = clawt_lrg_button(label, style, NULL, NULL);

    g_signal_connect_data(button, "clicked", clicked,
                          call_line_new(app, call), call_line_free, 0);
    lrg_widget_set_valign(button, LRG_ALIGN_CENTER);
    return button;
}

guint
clawt_lrg_calls_draw(ClawtLrgApp *app, LrgWidget *box, JsonArray *rings,
                     JsonArray *calls)
{
    guint drawn = 0;
    guint i;

    lrg_container_remove_all(LRG_CONTAINER(box));
    /* There is no microphone here, so it says where to answer. */
    for (i = 0; rings != NULL && i < json_array_get_length(rings); i++) {
        JsonObject *ring = json_array_get_object_element(rings, i);
        g_autofree gchar *text = clawt_call_ring_line(ring);
        g_autofree gchar *whole = NULL;
        LrgWidget *line;
        LrgWidget *label;

        if (text == NULL)
            continue;
        whole = g_strdup_printf("%s (answer with clawtilla call answer)",
                                text);
        line = clawt_lrg_hbox(12.0f);
        lrg_widget_add_class(line, "clawt-banner");
        lrg_container_set_padding(LRG_CONTAINER(line), 12.0f);
        label = clawt_lrg_one_line(whole, NULL);
        lrg_widget_set_fill_weight(label, 1.0f);
        lrg_widget_set_valign(label, LRG_ALIGN_CENTER);
        clawt_lrg_take(line, label);
        clawt_lrg_take(line, call_button(app, ring, "Decline", "danger",
                                         G_CALLBACK(on_ring_decline)));
        clawt_lrg_take(box, line);
        drawn++;
    }
    for (i = 0; calls != NULL && i < json_array_get_length(calls); i++) {
        JsonObject *call = json_array_get_object_element(calls, i);
        g_autofree gchar *text = clawt_call_status_line(call);
        LrgWidget *line;
        LrgWidget *label;

        if (text == NULL)
            continue;
        line = clawt_lrg_hbox(12.0f);
        lrg_widget_add_class(line, "clawt-banner");
        lrg_container_set_padding(LRG_CONTAINER(line), 12.0f);
        label = clawt_lrg_one_line(text, NULL);
        lrg_widget_set_fill_weight(label, 1.0f);
        lrg_widget_set_valign(label, LRG_ALIGN_CENTER);
        clawt_lrg_take(line, label);
        clawt_lrg_take(line, call_button(app, call, "Read along", "flat",
                                         G_CALLBACK(on_call_read)));
        clawt_lrg_take(line, call_button(app, call, "Hang up", "danger",
                                         G_CALLBACK(on_call_hang_up)));
        clawt_lrg_take(box, line);
        drawn++;
    }
    lrg_widget_set_visible(box, drawn > 0);
    return drawn;
}
