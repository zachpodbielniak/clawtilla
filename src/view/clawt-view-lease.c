/*
 * clawt-view-lease.c - remote view: one room's offer, as both sides see it
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-view-lease.h"
#include "../clawt-error.h"

struct _ClawtViewLease {
    gint       ref_count;
    gchar     *id;
    gchar     *room;
    gchar     *agent;
    JsonArray *endpoints;
    gboolean   drive;
    gint64     expires_at;
};

G_DEFINE_BOXED_TYPE(ClawtViewLease, clawt_view_lease,
                    clawt_view_lease_ref, clawt_view_lease_unref)

ClawtViewLease *
clawt_view_lease_new(const gchar *id,
                     const gchar *room,
                     const gchar *agent,
                     JsonArray   *endpoints,
                     gboolean     drive,
                     gint64       expires_at)
{
    ClawtViewLease *self;

    g_return_val_if_fail(id != NULL, NULL);
    g_return_val_if_fail(room != NULL, NULL);
    g_return_val_if_fail(agent != NULL, NULL);

    self = g_new0(ClawtViewLease, 1);
    self->ref_count = 1;
    self->id = g_strdup(id);
    self->room = g_strdup(room);
    self->agent = g_strdup(agent);
    self->endpoints = endpoints != NULL ? json_array_ref(endpoints)
                                        : json_array_new();
    self->drive = drive;
    self->expires_at = expires_at;
    return self;
}

static gboolean
read_string(JsonObject *object, const gchar *name, const gchar **out,
            GError **error)
{
    JsonNode *node = json_object_get_member(object, name);

    if (node == NULL || json_node_get_value_type(node) != G_TYPE_STRING) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                    "a remote-view lease needs a string \"%s\"", name);
        return FALSE;
    }
    *out = json_node_get_string(node);
    return TRUE;
}

ClawtViewLease *
clawt_view_lease_new_from_json(JsonObject *object, GError **error)
{
    const gchar *id;
    const gchar *room;
    const gchar *agent;
    JsonNode *node;
    JsonArray *endpoints = NULL;
    gboolean drive;
    gint64 expires_at;

    g_return_val_if_fail(object != NULL, NULL);

    if (!read_string(object, "lease", &id, error) ||
        !read_string(object, "room", &room, error) ||
        !read_string(object, "agent", &agent, error))
        return NULL;

    /*
     * Typed reads, each refused when the type is wrong.  Reading a JSON
     * boolean with the string reader is the bug AGENTS.md names; here it
     * would draw a lease that can type as one that only looks.
     */
    node = json_object_get_member(object, "drive");
    if (node == NULL || json_node_get_value_type(node) != G_TYPE_BOOLEAN) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "a remote-view lease needs a boolean \"drive\"");
        return NULL;
    }
    drive = json_node_get_boolean(node);

    node = json_object_get_member(object, "expires_at");
    if (node == NULL || json_node_get_value_type(node) != G_TYPE_INT64) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "a remote-view lease needs an integer "
                            "\"expires_at\"");
        return NULL;
    }
    expires_at = json_node_get_int(node);

    node = json_object_get_member(object, "endpoints");
    if (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
        endpoints = json_node_get_array(node);

    return clawt_view_lease_new(id, room, agent, endpoints, drive,
                                expires_at);
}

ClawtViewLease *
clawt_view_lease_ref(ClawtViewLease *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);
    return self;
}

void
clawt_view_lease_unref(ClawtViewLease *self)
{
    if (self == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;

    g_free(self->id);
    g_free(self->room);
    g_free(self->agent);
    json_array_unref(self->endpoints);
    g_free(self);
}

const gchar *
clawt_view_lease_get_id(ClawtViewLease *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->id;
}

const gchar *
clawt_view_lease_get_room(ClawtViewLease *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->room;
}

const gchar *
clawt_view_lease_get_agent(ClawtViewLease *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->agent;
}

gboolean
clawt_view_lease_get_drive(ClawtViewLease *self)
{
    g_return_val_if_fail(self != NULL, FALSE);
    return self->drive;
}

gint64
clawt_view_lease_get_expires_at(ClawtViewLease *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->expires_at;
}

JsonArray *
clawt_view_lease_get_endpoints(ClawtViewLease *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->endpoints;
}

static const gchar *
endpoint_name(JsonNode *node)
{
    JsonObject *object;
    JsonNode *name;

    if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
        return NULL;
    object = json_node_get_object(node);
    if (object == NULL)
        return NULL;
    name = json_object_get_member(object, "name");
    if (name == NULL || json_node_get_value_type(name) != G_TYPE_STRING)
        return NULL;
    return json_node_get_string(name);
}

gboolean
clawt_view_lease_has_endpoint(ClawtViewLease *self, const gchar *name)
{
    guint i;

    g_return_val_if_fail(self != NULL, FALSE);

    if (name == NULL)
        return FALSE;

    for (i = 0; i < json_array_get_length(self->endpoints); i++) {
        if (g_strcmp0(endpoint_name(json_array_get_element(self->endpoints, i)),
                      name) == 0)
            return TRUE;
    }
    return FALSE;
}

JsonNode *
clawt_view_lease_to_json(ClawtViewLease *self, gboolean with_tools)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "lease");
    json_builder_add_string_value(builder, self->id);
    json_builder_set_member_name(builder, "room");
    json_builder_add_string_value(builder, self->room);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder, self->agent);
    json_builder_set_member_name(builder, "drive");
    json_builder_add_boolean_value(builder, self->drive);
    json_builder_set_member_name(builder, "expires_at");
    json_builder_add_int_value(builder, self->expires_at);
    json_builder_set_member_name(builder, "endpoints");
    json_builder_begin_array(builder);
    for (i = 0; i < json_array_get_length(self->endpoints); i++) {
        JsonNode *node = json_array_get_element(self->endpoints, i);
        const gchar *name = endpoint_name(node);

        if (name == NULL)
            continue;

        if (with_tools) {
            json_builder_add_value(builder, json_node_copy(node));
        } else {
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, name);
            json_builder_end_object(builder);
        }
    }
    json_builder_end_array(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

ClawtViewTone
clawt_view_lease_tone(ClawtViewLease *self)
{
    if (self == NULL)
        return CLAWT_VIEW_TONE_OFF;
    return self->drive ? CLAWT_VIEW_TONE_DRIVE : CLAWT_VIEW_TONE_OBSERVE;
}

gchar *
clawt_view_lease_label(ClawtViewLease *self)
{
    g_autoptr(GDateTime) until = NULL;
    g_autofree gchar *clock = NULL;
    ClawtViewTone tone = clawt_view_lease_tone(self);

    if (self == NULL)
        return NULL;

    until = g_date_time_new_from_unix_local_usec(self->expires_at);
    clock = until != NULL ? g_date_time_format(until, "%H:%M")
                          : g_strdup("?");

    /*
     * A switch with no default: a tone added later is a -Wswitch warning
     * here, never a banner that says nothing.
     */
    switch (tone) {
    case CLAWT_VIEW_TONE_OFF:
        return NULL;
    case CLAWT_VIEW_TONE_OBSERVE:
        return g_strdup_printf("Remote view: %s is observing your screen "
                               "until %s", self->agent, clock);
    case CLAWT_VIEW_TONE_DRIVE:
        return g_strdup_printf("Remote view: %s can see and control your "
                               "screen until %s", self->agent, clock);
    }
    return NULL;
}

const gchar *
clawt_view_tone_css_class(ClawtViewTone tone)
{
    switch (tone) {
    case CLAWT_VIEW_TONE_OFF:
        return "clawt-view-off";
    case CLAWT_VIEW_TONE_OBSERVE:
        return "clawt-view-observe";
    case CLAWT_VIEW_TONE_DRIVE:
        return "clawt-view-drive";
    }
    return "clawt-view-off";
}

/*
 * Two colours no palette uses for anything else: GNOME's dark orange for
 * looking and its dark red for acting.  Fixed rather than taken from the
 * palette on purpose -- remote view on must never be mistakable for an
 * accent the person picked -- and dark enough that white text on either
 * passes 4.5:1 (tests/test-view.c measures it).
 */
const gchar *
clawt_view_tone_color(ClawtViewTone tone)
{
    switch (tone) {
    case CLAWT_VIEW_TONE_OFF:
        return NULL;
    case CLAWT_VIEW_TONE_OBSERVE:
        return "#b54d00";
    case CLAWT_VIEW_TONE_DRIVE:
        return "#a51d2d";
    }
    return NULL;
}
