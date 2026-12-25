/*
 * clawt-ipc-proto.c - The frames clients and the daemon exchange
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "ipc/clawt-ipc-proto.h"

#include <errno.h>
#include <stdarg.h>
#include <string.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

/*
 * One setsockopt, named, so a failure says which knob refused.
 */
static gboolean
set_tcp_option(gint fd, gint option, const gchar *name, gint value,
               GError **error)
{
    if (setsockopt(fd, IPPROTO_TCP, option, &value, sizeof(value)) == 0)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                "could not set %s on this connection: %s", name,
                g_strerror(errno));

    return FALSE;
}

gboolean
clawt_ipc_socket_keepalive(GSocket *socket, GError **error)
{
    GSocketFamily family;
    gint fd;

    g_return_val_if_fail(G_IS_SOCKET(socket), FALSE);

    family = g_socket_get_family(socket);

    if (family != G_SOCKET_FAMILY_IPV4 && family != G_SOCKET_FAMILY_IPV6)
        return TRUE;

    /*
     * SO_KEEPALIVE alone is not the fix, because the kernel's default
     * idle is two hours: a client whose route went away goes on believing
     * it is connected for the whole afternoon, receives nothing, and
     * never reconnects -- which is indistinguishable from a fleet that
     * has stopped talking.  The three timers below are what make the
     * failure visible while somebody is still sitting there.
     */
    g_socket_set_keepalive(socket, TRUE);

    fd = g_socket_get_fd(socket);

#ifdef TCP_KEEPIDLE
    if (!set_tcp_option(fd, TCP_KEEPIDLE, "the keepalive idle time",
                        CLAWT_IPC_KEEPALIVE_IDLE_SECONDS, error))
        return FALSE;
#endif

#ifdef TCP_KEEPINTVL
    if (!set_tcp_option(fd, TCP_KEEPINTVL, "the keepalive interval",
                        CLAWT_IPC_KEEPALIVE_INTERVAL_SECONDS, error))
        return FALSE;
#endif

#ifdef TCP_KEEPCNT
    if (!set_tcp_option(fd, TCP_KEEPCNT, "the keepalive probe count",
                        CLAWT_IPC_KEEPALIVE_COUNT, error))
        return FALSE;
#endif

    /*
     * Keepalive never probes a connection with unacknowledged data, so
     * a peer that vanished mid-write is otherwise held until the
     * kernel's retransmissions run out -- about fifteen minutes, during
     * which the daemon believes a federated fleet is connected and a
     * request to it waits for an answer that cannot come.
     */
#ifdef TCP_USER_TIMEOUT
    if (!set_tcp_option(fd, TCP_USER_TIMEOUT, "the unacknowledged-data timeout",
                        CLAWT_IPC_USER_TIMEOUT_MS, error))
        return FALSE;
#endif

    return TRUE;
}

static gsize
json_text_size(const gchar *text)
{
    gsize size = 3;         /* the quotes, and what follows them */

    for (; text != NULL && *text != '\0'; text++) {
        guchar c = (guchar)*text;

        size += (c < 0x20 || c == 0x7f) ? 6
                : (c == '"' || c == '\\') ? 2 : 1;
    }

    return size;
}

gsize
clawt_ipc_json_size(JsonNode *node)
{
    gsize size = 3;

    if (node == NULL || JSON_NODE_HOLDS_NULL(node))
        return 5;

    if (JSON_NODE_HOLDS_OBJECT(node)) {
        JsonObject *object = json_node_get_object(node);
        JsonObjectIter iter;
        const gchar *name;
        JsonNode *member;

        if (object == NULL)
            return size;

        json_object_iter_init(&iter, object);
        while (json_object_iter_next(&iter, &name, &member))
            size += json_text_size(name) + clawt_ipc_json_size(member) + 1;

        return size;
    }

    if (JSON_NODE_HOLDS_ARRAY(node)) {
        JsonArray *array = json_node_get_array(node);
        guint length = array != NULL ? json_array_get_length(array) : 0;
        guint i;

        for (i = 0; i < length; i++)
            size += clawt_ipc_json_size(json_array_get_element(array, i)) + 1;

        return size;
    }

    if (json_node_get_value_type(node) == G_TYPE_STRING)
        return json_text_size(json_node_get_string(node));

    return 32;              /* a number or a boolean */
}

static JsonNode *
frame_new(const gchar *kind, const gchar *id)
{
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);
    JsonObject *object = json_object_new();

    json_object_set_int_member(object, "v", CLAWT_IPC_VERSION);
    json_object_set_string_member(object, "kind", kind);

    if (id != NULL)
        json_object_set_string_member(object, "id", id);

    json_node_take_object(node, object);

    return node;
}

JsonNode *
clawt_ipc_request_new(const gchar *kind, const gchar *id)
{
    g_return_val_if_fail(kind != NULL, NULL);

    return frame_new(kind, id);
}

JsonNode *
clawt_ipc_response_new(JsonNode *request, JsonNode *payload)
{
    JsonNode *frame;
    const gchar *kind = "response";

    if (request != NULL && clawt_ipc_frame_get_kind(request) != NULL)
        kind = clawt_ipc_frame_get_kind(request);

    frame = frame_new(kind, request != NULL
                            ? clawt_ipc_frame_get_id(request) : NULL);

    json_object_set_boolean_member(json_node_get_object(frame), "ok", TRUE);

    if (payload != NULL)
        clawt_ipc_frame_set_payload(frame, payload);

    return frame;
}

JsonNode *
clawt_ipc_error_new(JsonNode *request, gint code, const gchar *message)
{
    JsonNode *frame;
    JsonObject *object;
    g_autofree gchar *safe = NULL;

    frame = frame_new(request != NULL &&
                      clawt_ipc_frame_get_kind(request) != NULL
                          ? clawt_ipc_frame_get_kind(request) : "error",
                      request != NULL ? clawt_ipc_frame_get_id(request)
                                      : NULL);

    object = json_node_get_object(frame);
    json_object_set_boolean_member(object, "ok", FALSE);
    json_object_set_int_member(object, "code", code);

    /*
     * Redacted on the way out.  Error messages quote what failed, and what
     * failed is sometimes a command line with a token in it.
     */
    safe = clawt_redact_secrets(message != NULL ? message : "failed");
    json_object_set_string_member(object, "error", safe);

    return frame;
}

JsonNode *
clawt_ipc_event_new(ClawtEvent *event)
{
    JsonNode *frame;

    g_return_val_if_fail(event != NULL, NULL);

    frame = frame_new("event", NULL);
    clawt_ipc_frame_set_payload(frame, clawt_event_to_json(event));

    return frame;
}

gboolean
clawt_ipc_frame_validate(JsonNode *frame, GError **error)
{
    JsonObject *object;
    gint64 version;

    if (frame == NULL || !JSON_NODE_HOLDS_OBJECT(frame)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "a frame must be a JSON object");
        return FALSE;
    }

    object = json_node_get_object(frame);

    if (!json_object_has_member(object, "kind")) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the frame has no kind");
        return FALSE;
    }

    if (json_node_get_value_type(json_object_get_member(object, "kind")) !=
        G_TYPE_STRING) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the frame's kind is not a string");
        return FALSE;
    }

    version = (json_object_has_member(object, "v") &&
               json_node_get_value_type(json_object_get_member(object, "v")) ==
                   G_TYPE_INT64)
              ? json_object_get_int_member(object, "v") : 0;

    if (version != CLAWT_IPC_VERSION) {
        /*
         * Refused with both versions named.  "Protocol error" alone sends
         * people looking for a bug when the answer is that one half of the
         * install was upgraded and the other was not.
         */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                    "this frame speaks protocol version %" G_GINT64_FORMAT
                    ", but this build speaks %d -- the client and the "
                    "daemon are different versions",
                    version, CLAWT_IPC_VERSION);
        return FALSE;
    }

    return TRUE;
}

const gchar *
clawt_ipc_frame_get_kind(JsonNode *frame)
{
    JsonObject *object;

    if (frame == NULL || !JSON_NODE_HOLDS_OBJECT(frame))
        return NULL;

    object = json_node_get_object(frame);

    if (!json_object_has_member(object, "kind"))
        return NULL;

    if (json_node_get_value_type(json_object_get_member(object, "kind")) !=
        G_TYPE_STRING)
        return NULL;

    return json_object_get_string_member(object, "kind");
}

const gchar *
clawt_ipc_frame_get_id(JsonNode *frame)
{
    JsonObject *object;

    if (frame == NULL || !JSON_NODE_HOLDS_OBJECT(frame))
        return NULL;

    object = json_node_get_object(frame);

    if (!json_object_has_member(object, "id"))
        return NULL;

    if (json_node_get_value_type(json_object_get_member(object, "id")) !=
        G_TYPE_STRING)
        return NULL;

    return json_object_get_string_member(object, "id");
}

JsonObject *
clawt_ipc_frame_get_payload(JsonNode *frame)
{
    JsonObject *object;
    JsonNode *payload;

    if (frame == NULL || !JSON_NODE_HOLDS_OBJECT(frame))
        return NULL;

    object = json_node_get_object(frame);

    if (!json_object_has_member(object, "payload"))
        return NULL;

    payload = json_object_get_member(object, "payload");

    if (!JSON_NODE_HOLDS_OBJECT(payload))
        return NULL;

    return json_node_get_object(payload);
}

void
clawt_ipc_frame_set_payload(JsonNode *frame, JsonNode *payload)
{
    g_return_if_fail(frame != NULL && JSON_NODE_HOLDS_OBJECT(frame));
    g_return_if_fail(payload != NULL);

    json_object_set_member(json_node_get_object(frame), "payload", payload);
}

gboolean
clawt_ipc_frame_is_error(JsonNode *frame)
{
    JsonObject *object;

    if (frame == NULL || !JSON_NODE_HOLDS_OBJECT(frame))
        return TRUE;

    object = json_node_get_object(frame);

    if (!json_object_has_member(object, "ok"))
        return FALSE;

    return !json_object_get_boolean_member(object, "ok");
}

GError *
clawt_ipc_frame_to_error(JsonNode *frame)
{
    JsonObject *object;
    const gchar *message = "the daemon reported a failure";
    gint code = CLAWT_ERROR_FAILED;

    if (frame == NULL || !JSON_NODE_HOLDS_OBJECT(frame))
        return g_error_new_literal(CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                                   "unreadable reply");

    object = json_node_get_object(frame);

    /*
     * Type-checked like every other read of a peer's frame.  A reply with
     * "code" as a string is malformed, not a reason to hand json-glib
     * something it will complain about.
     */
    if (json_object_has_member(object, "error") &&
        json_node_get_value_type(json_object_get_member(object, "error")) ==
            G_TYPE_STRING)
        message = json_object_get_string_member(object, "error");

    if (json_object_has_member(object, "code") &&
        json_node_get_value_type(json_object_get_member(object, "code")) ==
            G_TYPE_INT64)
        code = (gint)json_object_get_int_member(object, "code");

    return g_error_new_literal(CLAWT_ERROR, code, message);
}

gchar *
clawt_ipc_frame_to_line(JsonNode *frame)
{
    g_autoptr(JsonGenerator) generator = NULL;
    g_autofree gchar *data = NULL;

    g_return_val_if_fail(frame != NULL, NULL);

    generator = json_generator_new();
    json_generator_set_root(generator, frame);
    data = json_generator_to_data(generator, NULL);

    return g_strdup_printf("%s\n", data);
}

JsonNode *
clawt_ipc_frame_from_line(const gchar *line, GError **error)
{
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError) local = NULL;
    JsonNode *root;

    g_return_val_if_fail(line != NULL, NULL);

    if (strlen(line) > CLAWT_IPC_MAX_FRAME_BYTES) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                    "frame of %u bytes exceeds the %d byte limit",
                    (guint)strlen(line), CLAWT_IPC_MAX_FRAME_BYTES);
        return NULL;
    }

    parser = json_parser_new();

    if (!json_parser_load_from_data(parser, line, -1, &local)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                    "could not parse the frame: %s", local->message);
        return NULL;
    }

    root = json_parser_get_root(parser);

    if (root == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the frame was empty");
        return NULL;
    }

    return json_node_copy(root);
}

const gchar *
clawt_ipc_payload_string(JsonObject *payload, const gchar *key)
{
    if (payload == NULL || key == NULL ||
        !json_object_has_member(payload, key))
        return NULL;

    if (json_node_get_value_type(json_object_get_member(payload, key)) !=
        G_TYPE_STRING)
        return NULL;

    return json_object_get_string_member(payload, key);
}

gint64
clawt_ipc_payload_int(JsonObject *payload, const gchar *key, gint64 fallback)
{
    if (payload == NULL || key == NULL ||
        !json_object_has_member(payload, key))
        return fallback;

    /*
     * A whole decimal number in a string is accepted too, for the reason
     * clawt_ipc_payload_boolean() gives: the bundled clients' payload
     * helpers emit only strings, so every "limit" they sent was read as
     * the fallback -- a history asked for 5000 messages came back with
     * the daemon's 50, and nothing said so (VENTURE #1002).
     */
    {
        JsonNode *node = json_object_get_member(payload, key);
        GType type = json_node_get_value_type(node);
        gint64 value;

        if (type == G_TYPE_INT64)
            return json_node_get_int(node);

        if (type == G_TYPE_STRING &&
            g_ascii_string_to_signed(json_node_get_string(node), 10,
                                     G_MININT64, G_MAXINT64, &value, NULL))
            return value;
    }

    return fallback;
}

JsonNode *
clawt_ipc_payload_changes(JsonNode    *payload,
                          JsonNode    *before,
                          const gchar *key,
                          gboolean     emptied)
{
    g_autoptr(JsonObject) changes = NULL;
    JsonObject *now;
    JsonObject *then;
    JsonObjectIter iter;
    const gchar *name;
    JsonNode *value;
    JsonNode *result;
    guint moved = 0;

    g_return_val_if_fail(payload != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);

    now = json_node_get_object(payload);
    then = before != NULL ? json_node_get_object(before) : NULL;

    if (now == NULL || then == NULL)
        return json_node_copy(payload);

    changes = json_object_new();
    json_object_iter_init(&iter, now);

    while (json_object_iter_next(&iter, &name, &value)) {
        JsonNode *was = json_object_get_member(then, name);

        if (g_strcmp0(name, key) != 0) {
            if (was != NULL && json_node_equal(was, value))
                continue;

            moved++;
        }

        json_object_set_member(changes, name, json_node_copy(value));
    }

    json_object_iter_init(&iter, then);

    while (emptied && json_object_iter_next(&iter, &name, &value)) {
        /*
         * Whatever kind of value it was.  This asked for text only, so a
         * number somebody emptied -- an error limit, runs per day -- was
         * neither sent nor said to be missing, and the save reported
         * nothing had changed (VENTURE #1034).
         */
        if (json_object_has_member(now, name))
            continue;

        json_object_set_null_member(changes, name);
        moved++;
    }

    if (moved == 0)
        return NULL;

    result = json_node_new(JSON_NODE_OBJECT);
    json_node_take_object(result, (JsonObject *)g_steal_pointer(&changes));

    return result;
}

GStrv
clawt_ipc_payload_strv(JsonObject *payload, const gchar *key)
{
    JsonArray *array;
    GPtrArray *out;
    guint i;

    if (payload == NULL || key == NULL ||
        !json_object_has_member(payload, key))
        return NULL;

    if (json_node_get_node_type(
            json_object_get_member(payload, key)) != JSON_NODE_ARRAY)
        return NULL;

    array = json_object_get_array_member(payload, key);
    out = g_ptr_array_new();

    for (i = 0; i < json_array_get_length(array); i++) {
        JsonNode *element = json_array_get_element(array, i);

        if (json_node_get_value_type(element) != G_TYPE_STRING)
            continue;

        g_ptr_array_add(out, g_strdup(json_node_get_string(element)));
    }

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(out, FALSE);
}

gboolean
clawt_ipc_payload_boolean(JsonObject *payload, const gchar *key,
                          gboolean fallback)
{
    if (payload == NULL || key == NULL ||
        !json_object_has_member(payload, key))
        return fallback;

    /*
     * "true" and "false" are accepted as well as real booleans.
     *
     * Clients build payloads from string pairs -- both bundled ones have
     * a build_payload(key, value, ...) helper that only ever emits
     * strings -- so a flag sent as "true" was silently read as the
     * fallback. That is the worst possible failure for a boolean: the
     * request succeeds and does the other thing.
     */
    {
        JsonNode *node = json_object_get_member(payload, key);
        GType type = json_node_get_value_type(node);

        if (type == G_TYPE_BOOLEAN)
            return json_object_get_boolean_member(payload, key);

        if (type == G_TYPE_STRING) {
            gboolean value = fallback;

            if (clawt_boolean_from_text(json_node_get_string(node), &value))
                return value;
        }
    }

    return fallback;
}

/* The array called @name in @object, or %NULL when it has none. */
static JsonArray *
reply_array(JsonObject *object, const gchar *name)
{
    JsonNode *node = object != NULL ? json_object_get_member(object, name)
                                    : NULL;

    return node != NULL && JSON_NODE_HOLDS_ARRAY(node)
        ? json_node_get_array(node) : NULL;
}

gchar *
clawt_ipc_reply_refusal_text(JsonNode *payload, guint *n_refused)
{
    JsonObject *object;
    JsonArray *refused;
    JsonArray *stopped;
    g_autoptr(GString) text = NULL;
    guint length;
    guint i;

    if (n_refused != NULL)
        *n_refused = 0;

    if (payload == NULL || !JSON_NODE_HOLDS_OBJECT(payload))
        return NULL;

    /*
     * A node can hold the object *type* and no object: that is what
     * json_node_new(JSON_NODE_OBJECT) builds, and what an empty reply
     * used to arrive as.  JSON_NODE_HOLDS_OBJECT() answers TRUE for it,
     * so the type check above is not enough to make the pointer safe.
     * Every client hands this function whatever the daemon answered, so
     * it has to be total over JsonNodes rather than over the ones the
     * daemon happens to build today.
     */
    object = json_node_get_object(payload);

    refused = reply_array(object, "refused");
    stopped = reply_array(object, "helpers_stopped");
    length = (refused != NULL) ? json_array_get_length(refused) : 0;

    if (length == 0 &&
        (stopped == NULL || json_array_get_length(stopped) == 0))
        return NULL;

    if (n_refused != NULL)
        *n_refused = length;

    text = g_string_new(NULL);

    for (i = 0; stopped != NULL && i < json_array_get_length(stopped); i++) {
        JsonObject *entry = json_array_get_object_element(stopped, i);

        g_string_append_printf(text, "%sThe helper %s was stopped: %s",
                               i > 0 ? "\n" : "",
                               clawt_ipc_payload_string(entry, "agent"),
                               clawt_ipc_payload_string(entry, "message"));
    }
    if (length == 0)
        return g_strdup(text->str);
    if (text->len > 0)
        g_string_append_c(text, '\n');

    for (i = 0; i < length; i++) {
        JsonObject *entry = json_array_get_object_element(refused, i);
        const gchar *agent = clawt_ipc_payload_string(entry, "agent");
        const gchar *message = clawt_ipc_payload_string(entry, "message");

        g_string_append_printf(text, "%s: %s\n",
                               (agent != NULL) ? agent : "?",
                               (message != NULL) ? message
                                                 : "its config was refused");
    }

    /*
     * Said in full rather than left to the reader.  "1 agent refused" does
     * not tell somebody that the agent is still running, which is the part
     * that decides whether they have to do anything about it now.
     */
    if (length == 1)
        g_string_append(text, "1 agent is still running against the "
                              "config.yaml it already had.");
    else
        g_string_append_printf(text, "%u agents are still running against "
                                     "the config.yaml they already had.",
                               length);

    return g_strdup(text->str);
}

JsonObject *
clawt_ipc_reply_object(JsonNode *reply)
{
    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return NULL;

    return json_node_get_object(reply);
}

JsonNode *
clawt_ipc_payload_new(const gchar *first_key, ...)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    const gchar *key = first_key;
    va_list args;

    json_builder_begin_object(builder);

    va_start(args, first_key);

    while (key != NULL) {
        const gchar *value = va_arg(args, const gchar *);

        /* NULL drops the member: absent and null mean different things */
        if (value != NULL) {
            json_builder_set_member_name(builder, key);
            json_builder_add_string_value(builder, value);
        }

        key = va_arg(args, const gchar *);
    }

    va_end(args);

    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

gchar *
clawt_ipc_reply_toast_text(const GError *error, JsonNode *reply)
{
    if (error != NULL) {
        /* the banner already says this, permanently */
        if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED))
            return NULL;

        return g_strdup(error->message);
    }

    return clawt_ipc_reply_refusal_text(reply, NULL);
}
