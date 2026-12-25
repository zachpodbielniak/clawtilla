/*
 * clawt-notify.c - How the fleet reaches the person running it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "clawt-http.h"
#include "integration/clawt-notify.h"

#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

#define USER_AGENT \
    "clawtilla/" G_STRINGIFY(CLAWT_VERSION_MAJOR) "." \
    G_STRINGIFY(CLAWT_VERSION_MINOR) "." G_STRINGIFY(CLAWT_VERSION_MICRO)

/*
 * A lock screen shows about this much and a phone banner rather less.
 * Anything past it is in the body, which every backend here keeps.
 */
#define SUMMARY_CHARS (140)

/* ── The notification ────────────────────────────────────────────── */

ClawtNotification *
clawt_notification_new(ClawtNotifyEvents  events,
                       const gchar       *agent_id,
                       const gchar       *agent_name,
                       const gchar       *title,
                       const gchar       *body)
{
    ClawtNotification *self = g_new0(ClawtNotification, 1);

    self->events = events;
    self->agent_id = g_strdup(agent_id);
    self->agent_name = g_strdup(agent_name);
    self->title = g_strdup(title);
    self->body = g_strdup(body);

    return self;
}

ClawtNotification *
clawt_notification_copy(ClawtNotification *self)
{
    ClawtNotification *copy;

    g_return_val_if_fail(self != NULL, NULL);

    copy = clawt_notification_new(self->events, self->agent_id,
                                  self->agent_name, self->title, self->body);
    copy->room_id = g_strdup(self->room_id);

    return copy;
}

void
clawt_notification_free(ClawtNotification *self)
{
    if (self == NULL)
        return;

    g_free(self->agent_id);
    g_free(self->agent_name);
    g_free(self->title);
    g_free(self->body);
    g_free(self->room_id);
    g_free(self);
}

G_DEFINE_BOXED_TYPE(ClawtNotification, clawt_notification,
                    clawt_notification_copy, clawt_notification_free)

gchar *
clawt_notify_summarize(const gchar *text, gsize max_chars)
{
    g_autofree gchar *flattened = NULL;
    GString *out;
    const gchar *p;
    gboolean space = FALSE;
    gsize kept = 0;

    if (text == NULL)
        return g_strdup("");

    if (max_chars == 0)
        max_chars = SUMMARY_CHARS;

    /*
     * Code fences go first and whole.  A model's answer often opens with
     * one, and the first hundred characters of a shell script tell a
     * person nothing about why they are being interrupted.
     */
    {
        GString *stripped = g_string_new(NULL);
        const gchar *cursor = text;

        while (*cursor != '\0') {
            const gchar *fence = strstr(cursor, "```");
            const gchar *close;

            if (fence == NULL) {
                g_string_append(stripped, cursor);
                break;
            }

            g_string_append_len(stripped, cursor, fence - cursor);
            close = strstr(fence + 3, "```");

            if (close == NULL)
                break;

            g_string_append_c(stripped, ' ');
            cursor = close + 3;
        }

        flattened = g_string_free(stripped, FALSE);
    }

    out = g_string_new(NULL);

    for (p = flattened; *p != '\0' && kept < max_chars; ) {
        gunichar c = g_utf8_get_char(p);

        if (g_unichar_isspace(c)) {
            space = TRUE;
            p = g_utf8_next_char(p);
            continue;
        }

        if (space && out->len > 0) {
            g_string_append_c(out, ' ');
            kept++;
        }

        space = FALSE;

        {
            const gchar *next = g_utf8_next_char(p);

            g_string_append_len(out, p, next - p);
            kept++;
            p = next;
        }
    }

    /* Only when something was actually left out. */
    if (*p != '\0')
        g_string_append(out, "\342\200\246");

    return g_string_free(out, FALSE);
}

ClawtNotifyEvents
clawt_notify_events_from_strv(const gchar *const *names, GError **error)
{
    ClawtNotifyEvents events = CLAWT_NOTIFY_EVENTS_NONE;
    guint i;

    for (i = 0; names != NULL && names[i] != NULL; i++) {
        guint value = 0;

        if (*names[i] == '\0')
            continue;

        if (!clawt_flags_from_nick(CLAWT_TYPE_NOTIFY_EVENTS, names[i],
                                   &value)) {
            /*
             * The list of what is available comes from the type, not
             * from this sentence.  It was written out by hand and had
             * already stopped being the whole list -- every
             * hand-maintained copy of an option's values in this tree
             * has drifted, and one inside a message telling somebody
             * what to type is the worst place for it to.
             */
            g_autofree gchar *offered =
                clawt_flags_list_nicks(CLAWT_TYPE_NOTIFY_EVENTS);

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "'%s' is not something to be notified about: use "
                        "%s", names[i], offered);
            return CLAWT_NOTIFY_EVENTS_NONE;
        }

        events |= (ClawtNotifyEvents)value;
    }

    return events;
}

/* ── Quiet hours ─────────────────────────────────────────────────── */

static gboolean
parse_time_of_day(const gchar *text, gint *out_minutes)
{
    gchar *end = NULL;
    gint64 hours;
    gint64 minutes;

    hours = g_ascii_strtoll(text, &end, 10);

    if (end == text || *end != ':' || hours < 0 || hours > 23)
        return FALSE;

    text = end + 1;
    minutes = g_ascii_strtoll(text, &end, 10);

    if (end == text || minutes < 0 || minutes > 59)
        return FALSE;

    while (*end == ' ')
        end++;

    if (*end != '\0')
        return FALSE;

    *out_minutes = (gint)(hours * 60 + minutes);

    return TRUE;
}

gboolean
clawt_notify_parse_quiet_hours(const gchar *text, gint *out_start,
                               gint *out_end)
{
    g_auto(GStrv) parts = NULL;

    g_return_val_if_fail(out_start != NULL, FALSE);
    g_return_val_if_fail(out_end != NULL, FALSE);

    if (text == NULL || *text == '\0')
        return FALSE;

    parts = g_strsplit(text, "-", 2);

    if (parts[0] == NULL || parts[1] == NULL)
        return FALSE;

    return parse_time_of_day(g_strstrip(parts[0]), out_start) &&
           parse_time_of_day(g_strstrip(parts[1]), out_end);
}

gboolean
clawt_notify_in_quiet_hours(gint start, gint end, gint minute_of_day)
{
    /*
     * A range that does not wrap is the simple one, and the rarer one:
     * people sleep across midnight, so 23:00-07:00 is the ordinary
     * spelling and it is the case that has to be right.
     */
    if (start <= end)
        return minute_of_day >= start && minute_of_day < end;

    return minute_of_day >= start || minute_of_day < end;
}

/* ── Priorities ──────────────────────────────────────────────────── */

const gchar *
clawt_notify_priority_for_ntfy(const gchar *priority)
{
    if (g_strcmp0(priority, "low") == 0)
        return "low";

    if (g_strcmp0(priority, "high") == 0)
        return "high";

    if (g_strcmp0(priority, "urgent") == 0)
        return "urgent";

    return "default";
}

gint
clawt_notify_priority_for_gotify(const gchar *priority)
{
    if (g_strcmp0(priority, "low") == 0)
        return 1;

    if (g_strcmp0(priority, "high") == 0)
        return 7;

    /*
     * gotify treats 8 and above as demanding attention -- that is what
     * turns off the auto-dismiss on its Android client.  Urgent has to
     * clear it or it means nothing.
     */
    if (g_strcmp0(priority, "urgent") == 0)
        return 9;

    return 5;
}

guchar
clawt_notify_priority_for_desktop(const gchar *priority)
{
    if (g_strcmp0(priority, "low") == 0)
        return 0;

    if (g_strcmp0(priority, "high") == 0 ||
        g_strcmp0(priority, "urgent") == 0)
        return 2;

    return 1;
}

/*
 * A homeserver answers a transaction id it has seen with the first event
 * and posts nothing, so one derived from the text swallowed every later
 * notification that said the same thing -- an agent stopping twice for
 * one reason, the test button pressed twice -- and each was reported as
 * sent.  Nothing here sends a notification a second time, so there is no
 * retry for a repeated id to serve.
 */
gchar *
clawt_notify_matrix_send_url(const gchar *base, const gchar *room)
{
    g_autofree gchar *escaped = NULL;
    g_autofree gchar *serial = NULL;

    g_return_val_if_fail(base != NULL && room != NULL, NULL);

    escaped = g_uri_escape_string(room, NULL, FALSE);
    serial = g_uuid_string_random();

    return g_strdup_printf(
        "%s/_matrix/client/v3/rooms/%s/send/m.room.message/clawt-%s", base,
        escaped, serial);
}

/* ── The command backend ─────────────────────────────────────────── */

static gchar *
substitute(const gchar *text, ClawtNotification *notification,
           gboolean *used)
{
    GString *out = g_string_new(NULL);
    const gchar *p = text;

    while (*p != '\0') {
        const gchar *open = strstr(p, "{{");
        const gchar *close;
        g_autofree gchar *key = NULL;

        if (open == NULL) {
            g_string_append(out, p);
            break;
        }

        close = strstr(open, "}}");

        if (close == NULL) {
            g_string_append(out, p);
            break;
        }

        g_string_append_len(out, p, open - p);
        key = g_strndup(open + 2, close - open - 2);

        if (g_strcmp0(key, "title") == 0) {
            g_string_append(out, notification->title != NULL
                                 ? notification->title : "");
            *used = TRUE;
        } else if (g_strcmp0(key, "body") == 0) {
            g_string_append(out, notification->body != NULL
                                 ? notification->body : "");
            *used = TRUE;
        } else if (g_strcmp0(key, "agent") == 0) {
            g_string_append(out, notification->agent_id != NULL
                                 ? notification->agent_id : "");
            *used = TRUE;
        } else {
            /* Left alone: it is not ours, so it is somebody's literal. */
            g_string_append_len(out, open, (close + 2) - open);
        }

        p = close + 2;
    }

    return g_string_free(out, FALSE);
}

GStrv
clawt_notify_expand_argv(const gchar        *command,
                         const gchar *const *args,
                         ClawtNotification  *notification)
{
    g_autoptr(GPtrArray) argv = NULL;
    gboolean used = FALSE;
    guint i;

    g_return_val_if_fail(command != NULL, NULL);
    g_return_val_if_fail(notification != NULL, NULL);

    argv = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(argv, g_strdup(command));

    for (i = 0; args != NULL && args[i] != NULL; i++)
        g_ptr_array_add(argv, substitute(args[i], notification, &used));

    /*
     * A program with no placeholders anywhere gets the text appended,
     * which is what makes `command: receipt-print` work with nothing
     * else written down.
     */
    if (!used) {
        g_ptr_array_add(argv, g_strdup(notification->title != NULL
                                       ? notification->title : ""));

        if (notification->body != NULL && *notification->body != '\0')
            g_ptr_array_add(argv, g_strdup(notification->body));
    }

    g_ptr_array_add(argv, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&argv), FALSE);
}

/* ── Sending ─────────────────────────────────────────────────────── */

static SoupSession *
notify_session(void)
{
    static SoupSession *session = NULL;

    if (session == NULL)
        session = clawt_http_session_new_with_options("user-agent", USER_AGENT,
                                                "timeout", 15, NULL);

    return session;
}

static void
on_http_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GBytes) body = NULL;
    g_autoptr(GError) error = NULL;
    SoupMessage *message = g_task_get_task_data(task);
    guint status;

    body = clawt_http_send_and_read_finish(SOUP_SESSION(source), result,
                                           &error);

    if (body == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    status = soup_message_get_status(message);

    if (status < 200 || status >= 300) {
        gsize size = 0;
        const gchar *data = g_bytes_get_data(body, &size);
        g_autofree gchar *whole = clawt_utf8_from_bytes(
            data != NULL ? data : "", size);
        g_autofree gchar *text = clawt_utf8_cap(whole, 200);

        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                                "the server answered %u: %s", status, text);
        return;
    }

    g_task_return_boolean(task, TRUE);
}

static void
send_http(GTask *task, SoupMessage *message)
{
    g_task_set_task_data(task, message, g_object_unref);

    soup_session_send_and_read_async(notify_session(), message,
                                     G_PRIORITY_DEFAULT,
                                     g_task_get_cancellable(task),
                                     on_http_sent, task);
}

static void
send_ntfy(GTask *task, ClawtIntegrationBinding *binding,
          ClawtNotification *notification, const gchar *token)
{
    const gchar *url = clawt_integration_binding_get_string(binding, "url");
    const gchar *priority =
        clawt_integration_binding_get_string(binding, "priority");
    SoupMessage *message;
    SoupMessageHeaders *headers;
    g_autoptr(GBytes) bytes = NULL;
    const gchar *body;

    if (url == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                                "ntfy needs a url, such as "
                                "https://ntfy.sh/your-topic");
        g_object_unref(task);
        return;
    }

    message = clawt_http_message_new("POST", url,
                                     CLAWT_HTTP_CARRIES_CREDENTIALS);

    if (message == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                                "%s is not a URL this can post to", url);
        g_object_unref(task);
        return;
    }

    headers = soup_message_get_request_headers(message);

    /*
     * ntfy takes the title out of a header and the message out of the
     * body, so a body that is empty would arrive as a notification with
     * a title and nothing in it -- which several clients render as
     * nothing at all.
     */
    if (notification->title != NULL)
        soup_message_headers_replace(headers, "Title", notification->title);

    soup_message_headers_replace(headers, "Priority",
                                 clawt_notify_priority_for_ntfy(priority));
    soup_message_headers_replace(headers, "Tags", "robot");

    if (token != NULL && *token != '\0') {
        g_autofree gchar *bearer = g_strconcat("Bearer ", token, NULL);

        soup_message_headers_replace(headers, "Authorization", bearer);
        memset(bearer, 0, strlen(bearer));
    }

    body = (notification->body != NULL && *notification->body != '\0')
        ? notification->body
        : (notification->title != NULL ? notification->title : " ");

    bytes = g_bytes_new(body, strlen(body));
    soup_message_set_request_body_from_bytes(message, "text/plain", bytes);

    send_http(task, message);
}

static void
send_gotify(GTask *task, ClawtIntegrationBinding *binding,
            ClawtNotification *notification, const gchar *token)
{
    const gchar *url = clawt_integration_binding_get_string(binding, "url");
    const gchar *priority =
        clawt_integration_binding_get_string(binding, "priority");
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = NULL;
    g_autofree gchar *payload = NULL;
    g_autofree gchar *endpoint = NULL;
    g_autoptr(GBytes) bytes = NULL;
    SoupMessage *message;

    if (url == NULL || token == NULL || *token == '\0') {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                                "gotify needs a url and an application "
                                "token");
        g_object_unref(task);
        return;
    }

    /*
     * The token goes in a header rather than the query string.  Gotify
     * accepts either, and a URL is the one place a credential reliably
     * ends up in somebody's proxy log.
     */
    {
        gsize length = strlen(url);

        while (length > 0 && url[length - 1] == '/')
            length--;

        endpoint = g_strdup_printf("%.*s/message", (int)length, url);
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "title");
    json_builder_add_string_value(builder, notification->title != NULL
                                           ? notification->title : "");
    json_builder_set_member_name(builder, "message");
    json_builder_add_string_value(builder, notification->body != NULL
                                           ? notification->body : "");
    json_builder_set_member_name(builder, "priority");
    json_builder_add_int_value(builder,
                               clawt_notify_priority_for_gotify(priority));
    json_builder_end_object(builder);

    root = json_builder_get_root(builder);
    json_generator_set_root(generator, root);
    payload = json_generator_to_data(generator, NULL);

    message = clawt_http_message_new("POST", endpoint,
                                     CLAWT_HTTP_CARRIES_CREDENTIALS);

    if (message == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                                "%s is not a URL this can post to", endpoint);
        g_object_unref(task);
        return;
    }

    soup_message_headers_replace(soup_message_get_request_headers(message),
                                 "X-Gotify-Key", token);

    bytes = g_bytes_new(payload, strlen(payload));
    soup_message_set_request_body_from_bytes(message, "application/json",
                                             bytes);

    send_http(task, message);
}

static void
send_matrix(GTask *task, ClawtIntegrationBinding *binding,
            ClawtNotification *notification, const gchar *token)
{
    const gchar *homeserver =
        clawt_integration_binding_get_string(binding, "homeserver");
    const gchar *room = clawt_integration_binding_get_string(binding, "room");
    g_autofree gchar *base = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *payload = NULL;
    g_autofree gchar *text = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = NULL;
    g_autoptr(GBytes) bytes = NULL;
    SoupMessage *message;

    if (homeserver == NULL || room == NULL || token == NULL ||
        *token == '\0') {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                                "a Matrix notifier needs a homeserver, a "
                                "room and a token");
        g_object_unref(task);
        return;
    }

    {
        const gchar *problem = clawt_matrix_cleartext_problem(homeserver);

        if (problem != NULL) {
            g_task_return_new_error(task, CLAWT_ERROR,
                                    CLAWT_ERROR_INVALID_ARGUMENT,
                                    "%s", problem);
            g_object_unref(task);
            return;
        }
    }

    base = clawt_matrix_base_url(homeserver);

    if (base == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                                "'%s' is not a homeserver address",
                                homeserver);
        g_object_unref(task);
        return;
    }

    url = clawt_notify_matrix_send_url(base, room);

    text = (notification->body != NULL && *notification->body != '\0')
        ? g_strdup_printf("%s\n\n%s", notification->title, notification->body)
        : g_strdup(notification->title != NULL ? notification->title : "");

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "msgtype");
    json_builder_add_string_value(builder, "m.text");
    json_builder_set_member_name(builder, "body");
    json_builder_add_string_value(builder, text);
    json_builder_end_object(builder);

    root = json_builder_get_root(builder);
    json_generator_set_root(generator, root);
    payload = json_generator_to_data(generator, NULL);

    message = clawt_http_message_new("PUT", url,
                                     CLAWT_HTTP_CARRIES_CREDENTIALS);

    if (message == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                                "that room id does not make a usable URL");
        g_object_unref(task);
        return;
    }

    {
        g_autofree gchar *bearer = g_strconcat("Bearer ", token, NULL);

        soup_message_headers_replace(soup_message_get_request_headers(message),
                                     "Authorization", bearer);
        memset(bearer, 0, strlen(bearer));
    }

    bytes = g_bytes_new(payload, strlen(payload));
    soup_message_set_request_body_from_bytes(message, "application/json",
                                             bytes);

    send_http(task, message);
}

static void
on_desktop_notified(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GVariant) reply = NULL;
    g_autoptr(GError) error = NULL;

    reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result,
                                          &error);

    if (reply == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_task_return_boolean(task, TRUE);
}

/*
 * Spoken to over D-Bus rather than by running notify-send.
 *
 * notify-send is a thin wrapper around this same call, so spawning it
 * buys a process and a PATH dependency and nothing else -- and the
 * daemon may be running as a systemd user service where a program on
 * PATH is a less certain thing than the session bus it is already on.
 */
/* What the desktop call carries, kept while the session bus is found. */
typedef struct {
    gchar   *priority;
    gchar   *title;
    gchar   *body;
} DesktopSend;

static void
desktop_send_free(DesktopSend *send)
{
    g_free(send->priority);
    g_free(send->title);
    g_free(send->body);
    g_free(send);
}

static void
on_desktop_bus(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GTask *task = user_data;
    DesktopSend *send = g_task_get_task_data(task);
    g_autoptr(GDBusConnection) bus = NULL;
    g_autoptr(GError) error = NULL;
    GVariantBuilder hints;
    GVariantBuilder actions;

    (void)source;

    bus = g_bus_get_finish(result, &error);

    if (bus == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&hints, "{sv}", "urgency",
                          g_variant_new_byte(
                              clawt_notify_priority_for_desktop(
                                  send->priority)));
    g_variant_builder_add(&hints, "{sv}", "category",
                          g_variant_new_string("im.received"));

    g_dbus_connection_call(bus,
                           "org.freedesktop.Notifications",
                           "/org/freedesktop/Notifications",
                           "org.freedesktop.Notifications",
                           "Notify",
                           g_variant_new("(susssasa{sv}i)",
                                         "clawtilla",
                                         0u,
                                         "dialog-information",
                                         send->title,
                                         send->body,
                                         &actions,
                                         &hints,
                                         -1),
                           G_VARIANT_TYPE("(u)"),
                           G_DBUS_CALL_FLAGS_NONE,
                           -1,
                           g_task_get_cancellable(task),
                           on_desktop_notified, task);
}

/*
 * Spoken to over D-Bus rather than by running notify-send: see above.
 * The session bus is found asynchronously (VENTURE #245) -- the first
 * time it is a connect and a handshake, on whatever loop the settle ran
 * on -- and the call is made once it answers.
 */
static void
send_desktop(GTask *task, ClawtIntegrationBinding *binding,
             ClawtNotification *notification)
{
    DesktopSend *send = g_new0(DesktopSend, 1);

    send->priority = g_strdup(
        clawt_integration_binding_get_string(binding, "priority"));

    /* Agent-written text; "s" in g_variant_new() refuses invalid UTF-8. */
    send->title = g_utf8_make_valid(notification->title != NULL
                                    ? notification->title : "", -1);
    send->body = g_utf8_make_valid(notification->body != NULL
                                   ? notification->body : "", -1);
    g_task_set_task_data(task, send, (GDestroyNotify)desktop_send_free);

    g_bus_get(G_BUS_TYPE_SESSION, g_task_get_cancellable(task),
              on_desktop_bus, task);
}

static void
on_command_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;

    if (!g_subprocess_wait_check_finish(G_SUBPROCESS(source), result,
                                        &error)) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_task_return_boolean(task, TRUE);
}

static void
send_command(GTask *task, ClawtIntegrationBinding *binding,
             ClawtNotification *notification)
{
    const gchar *command =
        clawt_integration_binding_get_string(binding, "command");
    g_auto(GStrv) args = NULL;
    g_auto(GStrv) argv = NULL;
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(GError) error = NULL;

    if (command == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                                "a command notifier needs a command");
        g_object_unref(task);
        return;
    }

    args = clawt_integration_binding_get_string_list(binding, "args");
    argv = clawt_notify_expand_argv(command, (const gchar *const *)args,
                                    notification);

    /*
     * Output is discarded rather than captured.  This is a fire-and-
     * forget notifier: a receipt printer's chatter is not something the
     * daemon has any use for, and reading it would mean keeping pipes
     * open for a process nobody is waiting on.
     */
    process = g_subprocess_newv((const gchar *const *)argv,
                                G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                &error);

    if (process == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    g_subprocess_wait_check_async(process, g_task_get_cancellable(task),
                                  on_command_done, task);
}

/* ── Apprise ─────────────────────────────────────────────────────── */

gchar *
clawt_notify_apprise_write_config(const gchar *urls, GError **error)
{
    g_autofree gchar *path = NULL;
    gint fd;
    gsize length;
    gsize written = 0;

    g_return_val_if_fail(urls != NULL, NULL);

    /*
     * mkstemp() opens 0600 and refuses an existing name, so there is no
     * moment at which another user could read the file or have planted
     * one under its name.
     */
    fd = g_file_open_tmp("clawt-apprise-XXXXXX.txt", &path, error);

    if (fd < 0)
        return NULL;

    length = strlen(urls);

    while (written < length) {
        gssize n = write(fd, urls + written, length - written);

        if (n < 0) {
            if (errno == EINTR)
                continue;

            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "could not write the Apprise configuration: %s",
                        g_strerror(errno));
            close(fd);
            g_unlink(path);
            return NULL;
        }

        written += (gsize)n;
    }

    if (close(fd) != 0) {
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                    "could not write the Apprise configuration: %s",
                    g_strerror(errno));
        g_unlink(path);
        return NULL;
    }

    return g_steal_pointer(&path);
}

GStrv
clawt_notify_apprise_argv(const gchar *program,
                          const gchar *config_path,
                          const gchar *title)
{
    GStrvBuilder *builder;
    GStrv argv;

    g_return_val_if_fail(config_path != NULL, NULL);

    builder = g_strv_builder_new();
    g_strv_builder_add(builder, (program != NULL && *program != '\0')
                                ? program : "apprise");
    g_strv_builder_add(builder, "--config");
    g_strv_builder_add(builder, config_path);

    if (title != NULL && *title != '\0') {
        g_strv_builder_add(builder, "--title");
        g_strv_builder_add(builder, title);
    }

    argv = g_strv_builder_end(builder);
    g_strv_builder_unref(builder);

    return argv;
}

/* One running apprise: the file to delete once it has exited. */
typedef struct {
    GTask *task;
    gchar *config_path;
} AppriseRun;

static void
apprise_run_free(AppriseRun *run)
{
    /*
     * Deleted whatever happened: the file holds the URL, and a failed
     * send leaving it behind in the temporary directory would be the
     * credential kept on disk for no reason.
     */
    if (run->config_path != NULL)
        g_unlink(run->config_path);

    g_free(run->config_path);
    g_free(run);
}

static void
on_apprise_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    AppriseRun *run = user_data;
    GSubprocess *process = G_SUBPROCESS(source);
    g_autoptr(GBytes) err = NULL;
    g_autoptr(GError) error = NULL;
    GTask *task = run->task;

    if (!g_subprocess_communicate_finish(process, result, NULL, &err,
                                         &error)) {
        apprise_run_free(run);
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    /*
     * apprise says which service refused and why on stderr; its exit
     * status alone would be "exited with code 1".  Its stderr names a
     * service, not the URL: it masks credentials in what it prints.
     */
    if (!g_subprocess_get_successful(process)) {
        g_autofree gchar *said = NULL;

        if (err != NULL && g_bytes_get_size(err) > 0)
            said = clawt_notify_summarize(
                (const gchar *)g_bytes_get_data(err, NULL), 300);

        apprise_run_free(run);
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                                "apprise could not send it%s%s",
                                said != NULL ? ": " : "",
                                said != NULL ? said : "");
        g_object_unref(task);
        return;
    }

    apprise_run_free(run);
    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

static void
send_apprise(GTask *task, ClawtIntegrationBinding *binding,
             ClawtNotification *notification, const gchar *urls)
{
    g_auto(GStrv) argv = NULL;
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    g_autoptr(GBytes) body = NULL;
    g_autoptr(GError) error = NULL;
    AppriseRun *run;
    const gchar *text;

    if (urls == NULL || *urls == '\0') {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                                "an apprise notifier needs apprise_url, a "
                                "secret reference to its URL");
        g_object_unref(task);
        return;
    }

    run = g_new0(AppriseRun, 1);
    run->task = task;
    run->config_path = clawt_notify_apprise_write_config(urls, &error);

    if (run->config_path == NULL) {
        apprise_run_free(run);
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    argv = clawt_notify_apprise_argv(
        clawt_integration_binding_get_string(binding, "command"),
        run->config_path, notification->title);

    launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                         G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                         G_SUBPROCESS_FLAGS_STDERR_PIPE);
    process = g_subprocess_launcher_spawnv(launcher,
                                           (const gchar *const *)argv,
                                           &error);

    if (process == NULL) {
        apprise_run_free(run);
        g_prefix_error(&error, "could not run apprise (is it installed?): ");
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    /* The body on stdin: apprise reads it there when --body is absent. */
    text = (notification->body != NULL && *notification->body != '\0')
        ? notification->body
        : (notification->title != NULL ? notification->title : "");
    body = g_bytes_new(text, strlen(text));

    g_subprocess_communicate_async(process, body,
                                   g_task_get_cancellable(task),
                                   on_apprise_done, run);
}

void
clawt_notify_send_async(ClawtIntegrationBinding *binding,
                        ClawtNotification       *notification,
                        const gchar             *token,
                        GCancellable            *cancellable,
                        GAsyncReadyCallback      callback,
                        gpointer                 user_data)
{
    GTask *task;
    const gchar *nick;
    gint backend = CLAWT_NOTIFY_BACKEND_DESKTOP;

    g_return_if_fail(binding != NULL);
    g_return_if_fail(notification != NULL);

    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_notify_send_async);

    nick = clawt_integration_binding_get_string(binding, "backend");

    if (nick != NULL &&
        !clawt_enum_from_nick(CLAWT_TYPE_NOTIFY_BACKEND, nick, &backend)) {
        /* Walked from the enum, so a backend added there is named here. */
        g_autofree gchar *allowed = clawt_enum_nick_list(
            CLAWT_TYPE_NOTIFY_BACKEND);

        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                                "'%s' is not a notify backend: use one of %s",
                                nick, allowed);
        g_object_unref(task);
        return;
    }

    switch ((ClawtNotifyBackend)backend) {
    case CLAWT_NOTIFY_BACKEND_NTFY:
        send_ntfy(task, binding, notification, token);
        return;

    case CLAWT_NOTIFY_BACKEND_GOTIFY:
        send_gotify(task, binding, notification, token);
        return;

    case CLAWT_NOTIFY_BACKEND_MATRIX:
        send_matrix(task, binding, notification, token);
        return;

    case CLAWT_NOTIFY_BACKEND_COMMAND:
        send_command(task, binding, notification);
        return;

    case CLAWT_NOTIFY_BACKEND_APPRISE:
        send_apprise(task, binding, notification, token);
        return;

    case CLAWT_NOTIFY_BACKEND_DESKTOP:
    default:
        send_desktop(task, binding, notification);
        return;
    }
}

gboolean
clawt_notify_send_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── The notifier ────────────────────────────────────────────────── */

/* Somebody pressed Test. */
typedef struct {
    ClawtNotifier *notifier;    /* unowned; the task holds it as its source */
    gchar         *name;
    gchar         *note;        /* what they should know of a send, or NULL */
} TestSend;

/* A send held until its credential answers. */
typedef struct {
    ClawtNotifier           *notifier;
    TestSend                *test;          /* unowned: its task's; or NULL */
    ClawtIntegrationBinding *binding;
    ClawtSecretRef          *ref;
    ClawtNotification       *notification;
    GCancellable            *cancellable;
    GAsyncReadyCallback      callback;
    gpointer                 user_data;
} HeldSend;

struct _ClawtNotifier {
    GObject parent_instance;

    ClawtConfig  *config;     /* owned; replaced on reload */

    /*
     * Credentials, read when the configuration loads and again only after
     * a failure.
     *
     * A `{command: "pass show ..."}` reference against a locked password
     * manager waits for its whole timeout, so a send that needs one is
     * held meanwhile.  Reload ran it here, on the daemon's loop, once per
     * notifier -- having thrown the working token away first, so one
     * failure sent every later notification with no credential at all.
     */
    ClawtSecretCache *credentials;
};

G_DEFINE_FINAL_TYPE(ClawtNotifier, clawt_notifier, G_TYPE_OBJECT)

static void
wipe_token(gchar *token)
{
    if (token == NULL)
        return;

    memset(token, 0, strlen(token));
    g_free(token);
}

static void
clawt_notifier_finalize(GObject *object)
{
    ClawtNotifier *self = CLAWT_NOTIFIER(object);

    g_clear_object(&self->config);
    g_clear_object(&self->credentials);

    G_OBJECT_CLASS(clawt_notifier_parent_class)->finalize(object);
}

static void
clawt_notifier_class_init(ClawtNotifierClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_notifier_finalize;
}

static void
clawt_notifier_init(ClawtNotifier *self)
{
    self->credentials = clawt_secret_cache_new();
}

ClawtNotifier *
clawt_notifier_new(ClawtConfig *config)
{
    ClawtNotifier *self = g_object_new(CLAWT_TYPE_NOTIFIER, NULL);

    clawt_notifier_reload(self, config);

    return self;
}

/*
 * The reference to the credential @binding's backend sends, or %NULL
 * when it sends none.
 *
 * It is the token, except under Apprise, where it is the whole URL -- a
 * key of its own so that a URL is never written where a reader expects a
 * bare token.  The desktop and a command take none, so nothing about a
 * leftover `token:` holds them up.
 */
static ClawtSecretRef *
credential_ref_for(ClawtIntegrationBinding *binding)
{
    const gchar *nick = clawt_integration_binding_get_string(binding,
                                                             "backend");
    gint backend = CLAWT_NOTIFY_BACKEND_DESKTOP;

    /* An unknown backend is refused by the send, which names them all. */
    if (nick == NULL ||
        !clawt_enum_from_nick(CLAWT_TYPE_NOTIFY_BACKEND, nick, &backend))
        return NULL;

    switch ((ClawtNotifyBackend)backend) {
    case CLAWT_NOTIFY_BACKEND_NTFY:
    case CLAWT_NOTIFY_BACKEND_GOTIFY:
    case CLAWT_NOTIFY_BACKEND_MATRIX:
        return clawt_integration_binding_get_secret(binding, "token");

    case CLAWT_NOTIFY_BACKEND_APPRISE:
        return clawt_integration_binding_get_secret(binding, "apprise_url");

    case CLAWT_NOTIFY_BACKEND_DESKTOP:
    case CLAWT_NOTIFY_BACKEND_COMMAND:
        return NULL;
    }

    return NULL;
}

/* What the log calls the user of @binding's credential. */
static gchar *
credential_user(ClawtIntegrationBinding *binding)
{
    return g_strdup_printf("notify '%s'",
                           clawt_integration_binding_get_name(binding));
}

/*
 * Send with what the credential has, or say why it cannot be sent.
 *
 * Never without: a notifier that names a token means it, and a server
 * that wants one refuses the notification after this end has already
 * called it delivered.
 */
static void
credential_send(const gchar *token, const GError *problem,
                ClawtSecretRef *ref, ClawtIntegrationBinding *binding,
                ClawtNotification *notification, GCancellable *cancellable,
                GAsyncReadyCallback callback, gpointer user_data)
{
    if (token == NULL) {
        g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback,
                                           user_data);
        g_autofree gchar *described = clawt_secret_ref_describe(ref);

        g_task_set_source_tag(task, clawt_notify_send_async);
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                                "not sent: its credential could not be "
                                "resolved from %s: %s", described,
                                problem->message);
        return;
    }

    clawt_notify_send_async(binding, notification, token, cancellable,
                            callback, user_data);
}

/* Its credential has answered, one way or the other. */
static void
on_credential_answered(ClawtSecretCache *cache, gpointer user_data)
{
    HeldSend *held = user_data;
    g_autofree gchar *used_by = credential_user(held->binding);
    g_autoptr(GError) error = NULL;
    gchar *token = clawt_secret_cache_read(cache, held->ref, used_by, &error);

    /*
     * A test that arrives with last week's token says the token works, to
     * somebody who may be pressing it to see that the new one does.
     */
    if (held->test != NULL && token != NULL &&
        !clawt_secret_cache_is_current(cache, held->ref)) {
        g_autofree gchar *described = clawt_secret_ref_describe(held->ref);

        held->test->note = g_strdup_printf(
            "Its credential could not be read again from %s, so the one it "
            "had before was used; the daemon's log says why.", described);
    }

    credential_send(token, error, held->ref, held->binding,
                    held->notification, held->cancellable, held->callback,
                    held->user_data);

    wipe_token(token);
    clawt_secret_ref_free(held->ref);
    clawt_integration_binding_unref(held->binding);
    clawt_notification_free(held->notification);
    g_clear_object(&held->cancellable);
    g_object_unref(held->notifier);
    g_free(held);
}

/*
 * The one way out for a notification, a test or a real one.
 *
 * @test is a person pressing Test: they are asking whether it works now,
 * so a credential that failed is asked for at once and waited for.
 * A notification goes out with the token that last worked and waits only
 * when there is none.
 */
static void
send_through(ClawtNotifier *self, ClawtIntegrationBinding *binding,
             ClawtNotification *notification, TestSend *test,
             GCancellable *cancellable, GAsyncReadyCallback callback,
             gpointer user_data)
{
    g_autoptr(ClawtSecretRef) ref = credential_ref_for(binding);
    g_autofree gchar *used_by = credential_user(binding);
    HeldSend *held;

    if (ref == NULL) {
        clawt_notify_send_async(binding, notification, NULL, cancellable,
                                callback, user_data);
        return;
    }

    if (test == NULL) {
        g_autoptr(GError) error = NULL;
        gchar *token = clawt_secret_cache_read(self->credentials, ref,
                                               used_by, &error);

        /* None, but one is on its way: that one is worth the wait. */
        if (token != NULL ||
            !clawt_secret_cache_is_asking(self->credentials, ref)) {
            credential_send(token, error, ref, binding, notification,
                            cancellable, callback, user_data);
            wipe_token(token);
            return;
        }
    }

    /* Not the refusal of a moment ago, which is_ready() would settle for. */
    if (test != NULL &&
        !clawt_secret_cache_is_current(self->credentials, ref) &&
        !clawt_secret_cache_is_asking(self->credentials, ref))
        clawt_secret_cache_refresh(self->credentials, ref, used_by);

    held = g_new0(HeldSend, 1);
    held->notifier = g_object_ref(self);
    held->test = test;
    held->binding = clawt_integration_binding_ref(binding);
    held->ref = clawt_secret_ref_copy(ref);
    held->notification = clawt_notification_copy(notification);
    held->cancellable = (cancellable != NULL)
        ? g_object_ref(cancellable) : NULL;
    held->callback = callback;
    held->user_data = user_data;
    clawt_secret_cache_ask(self->credentials, ref, used_by,
                           on_credential_answered, held);
}

/* Read again what @binding sends, once per credential in one reload. */
static void
refresh_binding(ClawtNotifier *self, ClawtIntegrationBinding *binding,
                GHashTable *used)
{
    g_autoptr(ClawtSecretRef) ref = credential_ref_for(binding);
    g_autofree gchar *used_by = NULL;
    gchar *key;

    if (ref == NULL)
        return;

    key = clawt_secret_ref_describe(ref);

    if (!g_hash_table_add(used, key))
        return;

    used_by = credential_user(binding);
    clawt_secret_cache_refresh(self->credentials, ref, used_by);
}

void
clawt_notifier_reload(ClawtNotifier *self, ClawtConfig *config)
{
    g_autoptr(GHashTable) used = NULL;
    GPtrArray *instances;
    GPtrArray *agents;
    guint i;
    guint j;

    g_return_if_fail(CLAWT_IS_NOTIFIER(self));
    g_return_if_fail(CLAWT_IS_CONFIG(config));

    g_set_object(&self->config, config);
    clawt_secret_cache_set_config(self->credentials, config);
    clawt_secret_cache_expire(self->credentials);

    used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    instances = clawt_config_get_integrations(config);
    agents = clawt_config_get_agents(config);

    for (i = 0; instances != NULL && i < instances->len; i++) {
        ClawtIntegrationConfig *instance = g_ptr_array_index(instances, i);
        const ClawtIntegrationInfo *info = clawt_integration_find(
            clawt_integration_config_get_type_id(instance));
        g_autoptr(ClawtIntegrationBinding) binding = NULL;

        if (info == NULL || info->kind != CLAWT_INTEGRATION_KIND_NOTIFY)
            continue;

        binding = clawt_integration_binding_for_instance(instance, info,
                                                         NULL);
        refresh_binding(self, binding, used);
    }

    /* And as each agent has them, which may name a secret of its own. */
    for (i = 0; agents != NULL && i < agents->len; i++) {
        g_autoptr(GPtrArray) bindings = clawt_integration_resolve_for_agent(
            config, g_ptr_array_index(agents, i));

        for (j = 0; j < bindings->len; j++) {
            ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, j);

            if (clawt_integration_binding_get_info(binding)->kind ==
                CLAWT_INTEGRATION_KIND_NOTIFY)
                refresh_binding(self, binding, used);
        }
    }

    /* What nothing names any more goes. */
    clawt_secret_cache_keep(self->credentials, used);
}

static void
on_notification_sent(GObject *source, GAsyncResult *result,
                     gpointer user_data)
{
    g_autofree gchar *name = user_data;
    g_autoptr(GError) error = NULL;

    (void)source;

    /*
     * A failure is a warning and nothing more.  Whatever the
     * notification was about has already happened; failing louder than
     * this would mean the fleet's behaviour depended on whether a phone
     * was reachable.
     */
    if (!clawt_notify_send_finish(result, &error))
        g_warning("notify '%s': %s", name,
                  error != NULL ? error->message : "it was not accepted");
}

/*
 * Whether this instance wants to hear about this, right now.
 *
 * There is deliberately no way to ask this and be told yes regardless.
 * It used to take an `ignore_filters` flag that no caller ever set --
 * clawt_notifier_test_async() goes straight to clawt_notify_send_async()
 * instead, because a test send is not a notification: it has to reach
 * somebody at half past eleven at night and about an event class nobody
 * subscribed to, or a button that did nothing would be
 * indistinguishable from a broken notifier.  A parameter whose only
 * value is FALSE reads as a supported way round the filters, and the
 * next person to want one would have found it and used it.
 */
static gboolean
wants(ClawtIntegrationBinding *binding, ClawtNotifyEvents events)
{
    g_auto(GStrv) names = NULL;
    g_autoptr(GError) error = NULL;
    ClawtNotifyEvents wanted;
    const gchar *quiet;
    gint start = 0;
    gint end = 0;

    names = clawt_integration_binding_get_string_list(binding, "events");
    wanted = clawt_notify_events_from_strv((const gchar *const *)names,
                                           &error);

    if (error != NULL) {
        g_warning("notify '%s': %s",
                  clawt_integration_binding_get_name(binding),
                  error->message);
        return FALSE;
    }

    if ((wanted & events) == 0)
        return FALSE;

    quiet = clawt_integration_binding_get_string(binding, "quiet_hours");

    if (quiet == NULL || *quiet == '\0')
        return TRUE;

    if (!clawt_notify_parse_quiet_hours(quiet, &start, &end)) {
        /*
         * A range nobody can parse must not silence anything.  The
         * failure people would never find is a typo in a quiet-hours
         * string turning a notifier off for good.
         */
        g_warning("notify '%s': '%s' is not a time range such as "
                  "23:00-07:00; ignoring it",
                  clawt_integration_binding_get_name(binding), quiet);
        return TRUE;
    }

    {
        g_autoptr(GDateTime) now = g_date_time_new_now_local();
        gint minute_of_day = g_date_time_get_hour(now) * 60 +
                             g_date_time_get_minute(now);

        return !clawt_notify_in_quiet_hours(start, end, minute_of_day);
    }
}

/*
 * The line a lock screen shows.
 *
 * The agent's name leads, because the first question a person has when
 * their phone buzzes is which of them wants something.
 */
static gchar *
headline(ClawtIntegrationBinding *binding, ClawtNotification *notification)
{
    const gchar *override =
        clawt_integration_binding_get_string(binding, "title");

    if (override != NULL && *override != '\0')
        return g_strdup_printf("%s: %s", override,
                               notification->title != NULL
                                   ? notification->title : "");

    if (notification->agent_name != NULL &&
        *notification->agent_name != '\0')
        return g_strdup_printf("%s: %s", notification->agent_name,
                               notification->title != NULL
                                   ? notification->title : "");

    return g_strdup(notification->title != NULL ? notification->title : "");
}

static void
deliver(ClawtNotifier *self, ClawtIntegrationBinding *binding,
        ClawtNotification *notification)
{
    g_autoptr(ClawtNotification) shaped =
        clawt_notification_copy(notification);
    const gchar *name = clawt_integration_binding_get_name(binding);

    g_free(shaped->title);
    shaped->title = headline(binding, notification);

    send_through(self, binding, shaped, NULL, NULL, on_notification_sent,
                 g_strdup(name));
}

/*
 * Every notify binding for one agent, or for none in particular.
 *
 * An event with no agent -- a routine that failed before it started, a
 * daemon-level problem -- still has to reach somebody, so it goes to
 * every instance whose scope is `all`.
 */
static GPtrArray *
notifiers_for(ClawtNotifier *self, const gchar *agent_id)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_integration_binding_unref);
    ClawtAgentConfig *agent = (agent_id != NULL)
        ? clawt_config_get_agent(self->config, agent_id) : NULL;

    if (agent != NULL) {
        g_autoptr(GPtrArray) bindings =
            clawt_integration_resolve_for_agent(self->config, agent);
        guint i;

        for (i = 0; i < bindings->len; i++) {
            ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);

            if (clawt_integration_binding_get_info(binding)->kind ==
                CLAWT_INTEGRATION_KIND_NOTIFY)
                g_ptr_array_add(out,
                                clawt_integration_binding_ref(binding));
        }

        return out;
    }

    {
        GPtrArray *agents = clawt_config_get_agents(self->config);
        guint i;

        /*
         * With no agent to resolve against, borrow the first one there
         * is: a `scope: all` instance covers it, and that is exactly the
         * set we want.  A fleet with no agents at all has nobody to
         * notify about anything.
         */
        if (agents == NULL || agents->len == 0)
            return out;

        {
            ClawtAgentConfig *any = g_ptr_array_index(agents, 0);
            g_autoptr(GPtrArray) bindings =
                clawt_integration_resolve_for_agent(self->config, any);

            for (i = 0; i < bindings->len; i++) {
                ClawtIntegrationBinding *binding =
                    g_ptr_array_index(bindings, i);
                ClawtIntegrationConfig *instance;

                if (clawt_integration_binding_get_info(binding)->kind !=
                    CLAWT_INTEGRATION_KIND_NOTIFY)
                    continue;

                instance = clawt_config_get_integration(
                    self->config,
                    clawt_integration_binding_get_name(binding));

                if (instance == NULL ||
                    clawt_integration_config_get_scope(instance) !=
                        CLAWT_SCOPE_ALL)
                    continue;

                g_ptr_array_add(out,
                                clawt_integration_binding_ref(binding));
            }
        }
    }

    return out;
}

void
clawt_notifier_notify(ClawtNotifier *self, ClawtNotification *notification)
{
    g_autoptr(GPtrArray) bindings = NULL;
    guint i;

    g_return_if_fail(CLAWT_IS_NOTIFIER(self));
    g_return_if_fail(notification != NULL);

    if (self->config == NULL)
        return;

    bindings = notifiers_for(self, notification->agent_id);

    for (i = 0; i < bindings->len; i++) {
        ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);

        if (!wants(binding, notification->events))
            continue;

        deliver(self, binding, notification);
    }
}

/* ── Testing one ─────────────────────────────────────────────────── */

static void
test_send_free(TestSend *self)
{
    if (self == NULL)
        return;

    g_free(self->name);
    g_free(self->note);
    g_free(self);
}

static void
on_test_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    const TestSend *test = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;

    (void)source;

    if (!clawt_notify_send_finish(result, &error)) {
        /* An old token is the likeliest reason a server said no. */
        if (test->note != NULL) {
            g_autofree gchar *why = g_strdup_printf("%s. %s", error->message,
                                                    test->note);

            g_free(error->message);
            error->message = g_steal_pointer(&why);
        }

        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_task_return_boolean(task, TRUE);
}

void
clawt_notifier_test_async(ClawtNotifier       *self,
                          const gchar         *name,
                          GCancellable        *cancellable,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    GTask *task;
    ClawtIntegrationConfig *instance;
    const ClawtIntegrationInfo *info;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtNotification) notification = NULL;
    g_autoptr(GPtrArray) candidates = NULL;
    TestSend *test;
    guint i;

    g_return_if_fail(CLAWT_IS_NOTIFIER(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_notifier_test_async);

    instance = (name != NULL && self->config != NULL)
        ? clawt_config_get_integration(self->config, name) : NULL;

    if (instance == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                                "there is no integration called '%s'",
                                name != NULL ? name : "");
        g_object_unref(task);
        return;
    }

    info = clawt_integration_find(
        clawt_integration_config_get_type_id(instance));

    if (info == NULL || info->kind != CLAWT_INTEGRATION_KIND_NOTIFY) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                                "'%s' is not a notifier", name);
        g_object_unref(task);
        return;
    }

    /*
     * A binding is needed to read the settings through, and a binding
     * needs an agent.  Any agent it covers will do -- the values being
     * read are the instance's own -- so the first one in scope is used,
     * and a notifier covering nobody yet falls back to the instance's
     * own values with no agent at all.
     */
    {
        GPtrArray *agents = clawt_config_get_agents(self->config);

        candidates = g_ptr_array_new();

        for (i = 0; agents != NULL && i < agents->len; i++) {
            ClawtAgentConfig *agent = g_ptr_array_index(agents, i);

            if (clawt_integration_config_covers_agent(instance, agent))
                g_ptr_array_add(candidates, agent);
        }
    }

    binding = clawt_integration_binding_for_instance(
        instance, info,
        candidates->len > 0
            ? clawt_agent_config_get_id(g_ptr_array_index(candidates, 0))
            : NULL);

    notification = clawt_notification_new(
        CLAWT_NOTIFY_EVENTS_QUESTION, NULL, NULL,
        "clawtilla is working",
        "If you are reading this, this notifier can reach you.");

    test = g_new0(TestSend, 1);
    test->notifier = self;
    test->name = g_strdup(name);
    g_task_set_task_data(task, test, (GDestroyNotify)test_send_free);

    send_through(self, binding, notification, test, cancellable,
                 on_test_sent, task);
}

gboolean
clawt_notifier_test_finish(ClawtNotifier *self, GAsyncResult *result,
                           GError **error)
{
    return clawt_notifier_test_finish_full(self, result, NULL, error);
}

gboolean
clawt_notifier_test_finish_full(ClawtNotifier *self, GAsyncResult *result,
                                gchar **out_note, GError **error)
{
    const TestSend *test;

    g_return_val_if_fail(CLAWT_IS_NOTIFIER(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    /* None when it was refused before there was anything to send. */
    test = g_task_get_task_data(G_TASK(result));

    if (out_note != NULL)
        *out_note = test != NULL ? g_strdup(test->note) : NULL;

    return g_task_propagate_boolean(G_TASK(result), error);
}

gchar *
clawt_notify_test_text(JsonNode *reply)
{
    const gchar *note = clawt_ipc_payload_string(
        clawt_ipc_reply_object(reply), "note");

    return g_strconcat("Sent. If nothing arrived, the notifier is not "
                       "reaching you.", note != NULL ? " " : NULL, note, NULL);
}
