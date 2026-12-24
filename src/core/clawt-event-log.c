/*
 * clawt-event-log.c - The durable record of what happened
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* memmem(), memrchr() */
#endif

#include "clawtilla.h"
#include "core/clawt-event-log.h"

#include <glib/gstdio.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

struct _ClawtEventLog {
    GObject parent_instance;

    gchar         *dir;
    gint           retention_days;
    ClawtEventBus *bus;
    gulong         handler;
    gchar         *open_day; /* which file the handle below belongs to */
    FILE          *handle;
};

G_DEFINE_FINAL_TYPE(ClawtEventLog, clawt_event_log, G_TYPE_OBJECT)

ClawtEventLog *
clawt_event_log_new(const gchar *dir, gint retention_days)
{
    ClawtEventLog *self = g_object_new(CLAWT_TYPE_EVENT_LOG, NULL);

    self->dir = clawt_expand_path(dir);
    self->retention_days = retention_days;

    return self;
}

/*
 * One file per day, named by UTC date.
 *
 * Per-day rather than per-room: a room's history is already in its
 * transcript, and what the log is actually for is answering "what
 * happened around the time this went wrong", which is a question about
 * time and not about rooms.
 */
static gchar *
day_string(gint64 timestamp_us)
{
    g_autoptr(GDateTime) when = g_date_time_new_from_unix_utc(
        timestamp_us / G_USEC_PER_SEC);

    if (when == NULL)
        return g_strdup("unknown");

    return g_date_time_format(when, "%Y-%m-%d");
}

static FILE *
open_for(ClawtEventLog *self, gint64 timestamp_us, GError **error)
{
    g_autofree gchar *day = day_string(timestamp_us);
    g_autofree gchar *path = NULL;
    gint fd;

    if (self->handle != NULL && g_strcmp0(self->open_day, day) == 0)
        return self->handle;

    if (self->handle != NULL) {
        fclose(self->handle);
        self->handle = NULL;
    }

    if (!clawt_ensure_dir(self->dir, 0700, error))
        return NULL;

    {
        g_autofree gchar *filename = g_strdup_printf("%s.ndjson", day);

        path = g_build_filename(self->dir, filename, NULL);
    }

    /*
     * Opened with an explicit 0600 rather than through fopen, whose mode
     * is at the mercy of umask.  The log holds message bodies.
     */
    fd = g_open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE,
                    "could not open %s: %s", path, g_strerror(errno));
        return NULL;
    }

    self->handle = fdopen(fd, "a");
    if (self->handle == NULL) {
        close(fd);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE,
                    "could not open %s: %s", path, g_strerror(errno));
        return NULL;
    }

    g_free(self->open_day);
    self->open_day = g_strdup(day);

    return self->handle;
}

gboolean
clawt_event_log_append(ClawtEventLog *self, ClawtEvent *event, GError **error)
{
    g_autoptr(JsonNode) node = NULL;
    g_autoptr(JsonGenerator) generator = NULL;
    g_autofree gchar *line = NULL;
    FILE *handle;

    g_return_val_if_fail(CLAWT_IS_EVENT_LOG(self), FALSE);
    g_return_val_if_fail(event != NULL, FALSE);

    handle = open_for(self, clawt_event_get_timestamp(event), error);
    if (handle == NULL)
        return FALSE;

    node = clawt_event_to_json(event);
    generator = json_generator_new();
    json_generator_set_root(generator, node);
    line = json_generator_to_data(generator, NULL);

    if (fprintf(handle, "%s\n", line) < 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE,
                    "could not write to the event log: %s",
                    g_strerror(errno));
        return FALSE;
    }

    /*
     * Flushed per event.  The log is read after a crash more often than
     * during ordinary running, and a buffered tail lost at exactly that
     * moment is the part somebody needed.
     */
    fflush(handle);

    return TRUE;
}

static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtEventLog *self = user_data;
    g_autoptr(GError) error = NULL;

    (void)bus;

    /*
     * The log is the record, and a step is not part of one.  See
     * clawt_event_is_ephemeral().
     */
    if (clawt_event_is_ephemeral(event))
        return;

    if (!clawt_event_log_append(self, event, &error)) {
        /*
         * Warned once per failure rather than raised: losing the log is
         * bad, and stopping the daemon because it cannot write a log line
         * is worse.
         */
        g_warning("event log: %s", error->message);
    }
}

void
clawt_event_log_attach(ClawtEventLog *self, ClawtEventBus *bus)
{
    g_return_if_fail(CLAWT_IS_EVENT_LOG(self));
    g_return_if_fail(CLAWT_IS_EVENT_BUS(bus));

    if (self->bus != NULL && self->handler != 0)
        g_signal_handler_disconnect(self->bus, self->handler);

    /*
     * A reference rather than a borrowed pointer: the handler must be
     * disconnected at dispose time, and disconnecting from a bus that was
     * finalized first is a use-after-free.
     */
    g_clear_object(&self->bus);
    self->bus = g_object_ref(bus);
    self->handler = g_signal_connect(bus, "event",
                                     G_CALLBACK(on_bus_event), self);
}

static ClawtEvent *
event_from_json(JsonNode *node)
{
    JsonObject *object;
    ClawtEvent *event;

    if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
        return NULL;

    object = json_node_get_object(node);

    if (!json_object_has_member(object, "kind"))
        return NULL;

    event = clawt_event_new(
        json_object_get_string_member(object, "kind"),
        json_object_has_member(object, "subject")
            ? json_object_get_string_member(object, "subject") : NULL);

    if (json_object_has_member(object, "ts"))
        clawt_event_set_timestamp(event,
                                  json_object_get_int_member(object, "ts"));

    if (json_object_has_member(object, "cursor"))
        clawt_event_set_cursor(
            event, (guint64)json_object_get_int_member(object, "cursor"));

    if (json_object_has_member(object, "detail")) {
        JsonObject *detail = json_object_get_object_member(object, "detail");
        g_autoptr(GList) members = json_object_get_members(detail);
        GList *l;

        for (l = members; l != NULL; l = l->next)
            clawt_event_set_detail(
                event, l->data,
                json_object_get_string_member(detail, l->data));
    }

    return event;
}

/* How much of a day file is read at a time. */
#define READ_CHUNK_BYTES (64 * 1024)

/*
 * The longest line a read holds.  An event carries a message body at
 * most, and an IPC frame could not deliver a longer one anyway; a line
 * past this is skipped, so a file that is one enormous "line" costs its
 * bytes and never its size in memory.
 */
#define READ_LINE_MAX_BYTES (4 * 1024 * 1024)

/*
 * How far back past @since_us a read goes on inside one day before it
 * believes the rest is older too.  Lines are in the order they were
 * published, which is the order of their times but for a clock that was
 * stepped; an hour is far more than a clock correction moves it.
 */
#define READ_SINCE_SLACK_USEC (3600 * (gint64)G_USEC_PER_SEC)

/* What one read is looking for, and what it has found, newest first. */
typedef struct {
    const gchar  *subject;       /* nullable */
    gboolean      or_detail;     /* an `agent` detail of @subject too */
    const gchar  *needle;        /* what a matching line must contain */
    gint64        since_us;      /* 0 for no window */
    guint         limit;         /* 0 for all */
    GCancellable *cancellable;   /* nullable */
    GPtrArray    *out;           /* ClawtEvent, owned */
} EventQuery;

static gboolean
query_is_over(EventQuery *query)
{
    return (query->limit > 0 && query->out->len >= query->limit) ||
           g_cancellable_is_cancelled(query->cancellable);
}

static ClawtEvent *
event_from_line(const gchar *line, gsize length)
{
    g_autoptr(JsonParser) parser = json_parser_new();

    /*
     * A malformed line is skipped, not fatal.  The log is append-only
     * and flushed per line, so a crash mid-write leaves exactly one
     * truncated line -- refusing to read the file over it would throw
     * away the history somebody is trying to read.  A read on a worker
     * can also meet the line that is being appended right now; half of
     * one never parses either.
     */
    if (!json_parser_load_from_data(parser, line, (gssize)length, NULL))
        return NULL;

    return event_from_json(json_parser_get_root(parser));
}

/*
 * The time on @line without parsing it, or 0 when it is not where the
 * log writes it: ahead of the detail, as a number.  A quote inside a
 * JSON string is escaped, so no kind or subject can spell the member.
 */
static gint64
line_timestamp(const gchar *line, gsize length)
{
    static const gchar member[] = "\"ts\":";
    const gchar *at = memmem(line, length, member, sizeof(member) - 1);
    const gchar *end = line + length;
    gint64 value = 0;
    guint digits = 0;

    if (at == NULL)
        return 0;

    for (at += sizeof(member) - 1;
         at < end && g_ascii_isdigit(*at) && digits < 18; at++, digits++)
        value = value * 10 + (*at - '0');

    /* Digits up to the end are a line cut short; more is no time at all. */
    return (at < end && !g_ascii_isdigit(*at)) ? value : 0;
}

/* Adds the event on @line to @query if it is one that was asked for. */
static void
query_take_line(EventQuery *query, const gchar *line, gsize length)
{
    ClawtEvent *event;
    gint64 when;

    if (length == 0)
        return;

    /*
     * A time outside the window is seen without parsing: a condition's
     * look goes back over what the last one saw, and parsing that cost
     * more than finding what is new.
     */
    when = query->since_us > 0 ? line_timestamp(line, length) : 0;
    if (when > 0 && when <= query->since_us)
        return;

    /*
     * A cheap look before an expensive one.  The subject is a JSON
     * string member, so a line that does not contain it as a substring
     * cannot match -- and the reverse is not true, which is why the
     * parsed check below stays.  This is the difference between parsing
     * every line of a month and parsing the ones that could possibly
     * answer.
     */
    if (query->needle != NULL &&
        memmem(line, length, query->needle, strlen(query->needle)) == NULL)
        return;

    event = event_from_line(line, length);
    if (event == NULL)
        return;

    if ((query->subject != NULL &&
         g_strcmp0(clawt_event_get_subject(event), query->subject) != 0 &&
         (!query->or_detail ||
          g_strcmp0(clawt_event_get_detail(event, "agent"),
                    query->subject) != 0)) ||
        (query->since_us > 0 &&
         clawt_event_get_timestamp(event) <= query->since_us)) {
        clawt_event_free(event);
        return;
    }

    g_ptr_array_add(query->out, event);
}

/* Whether @line, and so everything before it, is older than the window. */
static gboolean
query_is_past_window(EventQuery *query, const gchar *line, gsize length)
{
    gint64 when = query->since_us > 0 ? line_timestamp(line, length) : 0;

    return when > 0 && when < query->since_us - READ_SINCE_SLACK_USEC;
}

/*
 * Reads up to @count bytes, all of them unless the file ends or fails.
 * @at is where from, or -1 for wherever the descriptor is.
 */
static gssize
read_fully(gint fd, gchar *into, gsize count, goffset at)
{
    gsize got = 0;

    while (got < count) {
        gssize n = at >= 0
            ? pread(fd, into + got, count - got, at + (goffset)got)
            : read(fd, into + got, count - got);

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -1;
        if (n == 0)
            break;
        got += (gsize)n;
    }

    return (gssize)got;
}

/*
 * One day, newest line first, from its end.
 *
 * It was loaded whole and split into lines, so it was in memory more
 * than twice over, and a subject that is nowhere in the log cost that
 * for every day kept (VENTURE #933).  Here @buffer holds the bytes from
 * the earliest one read up to the end of the line being looked for, at
 * the *end* of its room, so an earlier chunk goes in front without
 * moving anything: what is held is one chunk and one line.
 *
 * Where the file ends is asked once.  A line appended after that is the
 * next read's.
 */
static void
read_day_backwards(EventQuery *query, gint fd, goffset at)
{
    gsize room = READ_CHUNK_BYTES * 2;
    g_autofree gchar *buffer = g_malloc(room);
    gsize start = room;      /* the held bytes: [start, end) */
    gsize end = room;
    gboolean skipping = FALSE;   /* inside a line past the cap */

    while (at > 0 && !query_is_over(query)) {
        gsize count = (gsize)MIN(at, (goffset)READ_CHUNK_BYTES);
        gsize unscanned;
        gboolean first_line = TRUE;

        if (start < count) {
            gsize held = end - start;

            if (held + count > room) {
                gsize bigger = MAX(room * 2, held + count);
                gchar *moved = g_malloc(bigger);

                memcpy(moved + bigger - held, buffer + start, held);
                g_free(buffer);
                buffer = moved;
                room = bigger;
            } else {
                memmove(buffer + room - held, buffer + start, held);
            }

            end = room;
            start = end - held;
        }

        /* Short means the file shrank or failed: this day ends here. */
        if (read_fully(fd, buffer + start - count, count,
                       at - (goffset)count) != (gssize)count)
            return;

        unscanned = start;       /* no newline from here to @end */
        start -= count;
        at -= (goffset)count;

        while (!query_is_over(query)) {
            const gchar *newline = memrchr(buffer + start, '\n',
                                           unscanned - start);
            gsize line;

            if (newline == NULL)
                break;

            line = (gsize)(newline - buffer) + 1;

            if (skipping) {
                skipping = FALSE;
            } else {
                query_take_line(query, buffer + line, end - line);

                /* One line of each chunk says how far back this is. */
                if (first_line && end > line) {
                    first_line = FALSE;
                    if (query_is_past_window(query, buffer + line,
                                             end - line))
                        return;
                }
            }

            end = unscanned = line - 1;
        }

        if (skipping || end - start > READ_LINE_MAX_BYTES) {
            if (!skipping)
                g_info("event log: skipping a line longer than %d bytes",
                       READ_LINE_MAX_BYTES);
            skipping = TRUE;
            start = end;
        }
    }

    /* The first line of the file has no newline in front of it. */
    if (at == 0 && !skipping && !query_is_over(query))
        query_take_line(query, buffer + start, end - start);
}

/*
 * The same day from something that cannot be read from its end: forwards,
 * with the same bounds.  Only the last @limit matches are kept as it
 * goes, so what is held still does not grow with what is read.
 */
static void
read_day_forwards(EventQuery *query, gint fd)
{
    g_autoptr(GPtrArray) found = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_event_free);
    g_autofree gchar *chunk = g_malloc(READ_CHUNK_BYTES);
    g_autoptr(GString) line = g_string_new(NULL);
    guint wanted = query->limit > 0 ? query->limit - query->out->len : 0;
    EventQuery day = *query;
    gboolean skipping = FALSE;
    gssize got;

    day.out = found;
    day.limit = 0;

    while (!query_is_over(&day) &&
           (got = read_fully(fd, chunk, READ_CHUNK_BYTES, -1)) > 0) {
        const gchar *from = chunk;
        const gchar *stop = chunk + got;

        while (from < stop) {
            const gchar *newline = memchr(from, '\n', (gsize)(stop - from));
            const gchar *until = newline != NULL ? newline : stop;

            if (!skipping)
                g_string_append_len(line, from, until - from);
            if (line->len > READ_LINE_MAX_BYTES) {
                skipping = TRUE;
                g_string_truncate(line, 0);
            }
            if (newline == NULL)
                break;

            query_take_line(&day, line->str, line->len);
            g_string_truncate(line, 0);
            skipping = FALSE;
            from = newline + 1;
        }

        if (wanted > 0 && found->len > wanted)
            g_ptr_array_remove_range(found, 0, found->len - wanted);
    }

    query_take_line(&day, line->str, line->len);

    while (found->len > 0 && !query_is_over(query))
        g_ptr_array_add(query->out,
                        g_ptr_array_steal_index(found, found->len - 1));
}

static GPtrArray *read_matching(ClawtEventLog *self, const gchar *subject,
                                gboolean or_detail, gint64 since_us,
                                guint limit, GCancellable *cancellable);

GPtrArray *
clawt_event_log_read(ClawtEventLog *self, const gchar *subject, guint limit)
{
    return clawt_event_log_read_since(self, subject, 0, limit, NULL);
}

GPtrArray *
clawt_event_log_read_since(ClawtEventLog *self, const gchar *subject,
                           gint64 since_us, guint limit,
                           GCancellable *cancellable)
{
    return read_matching(self, subject, FALSE, since_us, limit, cancellable);
}

GPtrArray *
clawt_event_log_read_about(ClawtEventLog *self, const gchar *agent_id,
                           gint64 since_us, guint limit,
                           GCancellable *cancellable)
{
    return read_matching(self, agent_id, TRUE, since_us, limit, cancellable);
}

static GPtrArray *
read_matching(ClawtEventLog *self, const gchar *subject, gboolean or_detail,
              gint64 since_us, guint limit, GCancellable *cancellable)
{
    g_autoptr(GPtrArray) files = NULL;
    g_autoptr(GDir) dir = NULL;
    g_autofree gchar *first_day = NULL;
    g_autofree gchar *escaped = NULL;
    EventQuery query = { 0 };
    const gchar *name;
    guint i;

    g_return_val_if_fail(CLAWT_IS_EVENT_LOG(self), NULL);

    query.subject = subject;
    query.or_detail = or_detail;
    query.since_us = MAX(since_us, 0);
    query.limit = limit;
    query.cancellable = cancellable;
    query.out = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_event_free);

    /*
     * The bytes a line about @subject must hold.  A subject JSON escapes
     * is spelled differently in the file, so it has no such bytes and
     * every line is parsed.
     */
    if (subject != NULL) {
        escaped = g_strescape(subject, NULL);
        if (g_strcmp0(escaped, subject) == 0)
            query.needle = subject;
    }

    dir = g_dir_open(self->dir, 0, NULL);
    if (dir == NULL)
        return query.out;

    /*
     * An event is filed under the UTC day of its own time (open_for()),
     * so a file named for a day before the one @since_us falls in holds
     * nothing after it, and is not opened.  Names are ISO dates: the
     * comparison is a string's.
     */
    if (query.since_us > 0)
        first_day = day_string(query.since_us);

    files = g_ptr_array_new_with_free_func(g_free);

    while ((name = g_dir_read_name(dir)) != NULL) {
        if (!g_str_has_suffix(name, ".ndjson"))
            continue;
        if (first_day != NULL && strcmp(name, first_day) < 0)
            continue;
        g_ptr_array_add(files, g_strdup(name));
    }

    /*
     * Newest first, and stop once @limit is filled.
     *
     * Filenames are ISO dates, so sorting them sorts by time; this walks
     * that order backwards.  It used to read every retained day, parse
     * every line into a ClawtEvent, and only then throw all but the last
     * @limit away.  `daemon.event_log_days` defaults to 30, so a fleet
     * publishing fifty thousand events a day meant one and a half
     * million JsonParsers built and discarded to answer a request for
     * two hundred.
     */
    g_ptr_array_sort_values(files, (GCompareFunc)g_strcmp0);

    for (i = files->len; i > 0 && !query_is_over(&query); i--) {
        g_autofree gchar *path = g_build_filename(
            self->dir, g_ptr_array_index(files, i - 1), NULL);
        gint fd = g_open(path, O_RDONLY | O_CLOEXEC, 0);
        goffset size;

        /* Swept since the directory was listed, or unreadable. */
        if (fd < 0)
            continue;

        size = lseek(fd, 0, SEEK_END);
        if (size >= 0)
            read_day_backwards(&query, fd, size);
        else
            read_day_forwards(&query, fd);
        close(fd);
    }

    /*
     * Collected newest-first and handed back oldest-first, which is the
     * order every caller renders.
     */
    for (i = 0; i < query.out->len / 2; i++) {
        guint j = query.out->len - 1 - i;
        gpointer swap = g_ptr_array_index(query.out, i);

        g_ptr_array_index(query.out, i) = g_ptr_array_index(query.out, j);
        g_ptr_array_index(query.out, j) = swap;
    }

    return query.out;
}

guint
clawt_event_log_sweep(ClawtEventLog *self)
{
    g_autoptr(GDir) dir = NULL;
    g_autoptr(GDateTime) now = NULL;
    const gchar *name;
    guint removed = 0;

    g_return_val_if_fail(CLAWT_IS_EVENT_LOG(self), 0);

    if (self->retention_days <= 0)
        return 0;

    dir = g_dir_open(self->dir, 0, NULL);
    if (dir == NULL)
        return 0;

    now = g_date_time_new_now_utc();

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autoptr(GDateTime) file_day = NULL;
        g_autofree gchar *path = NULL;
        gint year = 0;
        gint month = 0;
        gint day = 0;

        if (!g_str_has_suffix(name, ".ndjson"))
            continue;

        if (sscanf(name, "%4d-%2d-%2d", &year, &month, &day) != 3)
            continue;

        file_day = g_date_time_new_utc(year, month, day, 0, 0, 0);
        if (file_day == NULL)
            continue;

        if (g_date_time_difference(now, file_day) <=
            (GTimeSpan)self->retention_days * G_TIME_SPAN_DAY)
            continue;

        path = g_build_filename(self->dir, name, NULL);

        /*
         * The file currently open is never swept.  Deleting it out from
         * under the handle would send every subsequent line to a file
         * nothing can find.
         */
        if (self->open_day != NULL && g_str_has_prefix(name, self->open_day))
            continue;

        if (g_unlink(path) == 0)
            removed++;
    }

    return removed;
}

static void
clawt_event_log_dispose(GObject *object)
{
    ClawtEventLog *self = CLAWT_EVENT_LOG(object);

    if (self->bus != NULL && self->handler != 0) {
        g_signal_handler_disconnect(self->bus, self->handler);
        self->handler = 0;
    }

    g_clear_object(&self->bus);

    if (self->handle != NULL) {
        fclose(self->handle);
        self->handle = NULL;
    }

    G_OBJECT_CLASS(clawt_event_log_parent_class)->dispose(object);
}

static void
clawt_event_log_finalize(GObject *object)
{
    ClawtEventLog *self = CLAWT_EVENT_LOG(object);

    g_free(self->dir);
    g_free(self->open_day);

    G_OBJECT_CLASS(clawt_event_log_parent_class)->finalize(object);
}

static void
clawt_event_log_class_init(ClawtEventLogClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_event_log_dispose;
    object_class->finalize = clawt_event_log_finalize;
}

static void
clawt_event_log_init(ClawtEventLog *self)
{
    self->retention_days = 0;
}
